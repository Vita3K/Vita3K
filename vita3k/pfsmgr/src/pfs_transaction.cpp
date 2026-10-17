// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include "savedata_transaction.h"

#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <util/log.h>

#include <algorithm>
#include <array>
#include <exception>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <stdio.h>
#endif
#endif

namespace pfsmgr::detail {
namespace fs = std::filesystem;

constexpr uint64_t max_file_size = 64 * 1024 * 1024;
constexpr uint64_t max_journal_size = 3 * max_file_size + 4096;
constexpr std::array<uint8_t, 8> magic{ 'V', '3', 'K', 'P', 'F', 'S', 'J', '1' };
constexpr std::array<uint8_t, 8> directory_magic{ 'V', '3', 'K', 'P', 'F', 'S', 'D', '1' };
constexpr std::array<uint8_t, 8> removal_magic{ 'V', '3', 'K', 'P', 'F', 'S', 'R', '1' };
constexpr size_t mac_size = 32;
constexpr auto directory_marker = ".vita3k-directory";

static void sync_directory(const fs::path &path);
static std::optional<std::array<uint8_t, mac_size>> authenticate(const Hash &key, std::span<const uint8_t> data);

static std::optional<fs::file_status> transaction_status(const fs::path &path) {
    std::error_code error;
    const auto status = fs::symlink_status(path, error);
    if (error && error != std::errc::no_such_file_or_directory) {
        LOG_ERROR("PFS: cannot inspect transaction path: {}", error.message());
        return std::nullopt;
    }
    return status;
}

static bool create_transaction_directory(const fs::path &path, const char *failure) {
    std::error_code error;
    if (fs::create_directory(path, error))
        return true;
    if (error)
        LOG_ERROR("{}: {}", failure, error.message());
    else
        LOG_ERROR("{}", failure);
    return false;
}

static void sync_file(const fs::path &path) {
#ifdef _WIN32
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        throw std::system_error(GetLastError(), std::system_category(), "PFS: cannot open file for synchronization");
    const bool success = FlushFileBuffers(handle) != 0;
    const auto error = success ? ERROR_SUCCESS : GetLastError();
    CloseHandle(handle);
    if (!success)
        throw std::system_error(error, std::system_category(), "PFS: cannot synchronize file");
#else
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0)
        throw std::system_error(errno, std::generic_category(), "PFS: cannot open file for synchronization");
    const int result = fsync(fd);
    const int error = errno;
    close(fd);
    if (result != 0)
        throw std::system_error(error, std::generic_category(), "PFS: cannot synchronize file");
#endif
}

static void publish_directory(const fs::path &from, const fs::path &to) {
#ifdef _WIN32
    if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH))
        throw fs::filesystem_error("PFS: cannot publish directory", from, to,
            std::error_code(GetLastError(), std::system_category()));
#elif defined(__linux__) && defined(SYS_renameat2)
    if (syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), 1) != 0)
        throw std::system_error(errno, std::generic_category(), "PFS: cannot publish directory");
#elif defined(__APPLE__)
    if (renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) != 0)
        throw std::system_error(errno, std::generic_category(), "PFS: cannot publish directory");
#else
    throw std::runtime_error("PFS: safe directory publication is unavailable on this platform");
#endif
    sync_directory(to.parent_path());
    if (from.parent_path() != to.parent_path())
        sync_directory(from.parent_path());
}

static void sync_directory(const fs::path &path) {
#ifndef _WIN32
    const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0)
        throw std::system_error(errno, std::generic_category(), "PFS: cannot open directory for synchronization");
    const int result = fsync(fd);
    const int error = errno;
    close(fd);
    if (result != 0)
        throw std::system_error(error, std::generic_category(), "PFS: cannot synchronize directory");
#else
    (void)path;
#endif
}

static void replace_file(const fs::path &from, const fs::path &to) {
#ifdef _WIN32
    const DWORD original_attributes = GetFileAttributesW(to.c_str());
    const bool clear_readonly = original_attributes != INVALID_FILE_ATTRIBUTES
        && (original_attributes & FILE_ATTRIBUTE_READONLY);
    if (clear_readonly) {
        DWORD writable_attributes = original_attributes & ~FILE_ATTRIBUTE_READONLY;
        if (writable_attributes == 0)
            writable_attributes = FILE_ATTRIBUTE_NORMAL;
        if (!SetFileAttributesW(to.c_str(), writable_attributes))
            throw fs::filesystem_error("PFS: cannot clear read-only file attribute", to,
                std::error_code(GetLastError(), std::system_category()));
    }
    DWORD publish_error = ERROR_SUCCESS;
    bool published = false;
    for (unsigned int attempt = 0; attempt < 5; ++attempt) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            published = true;
            break;
        }
        publish_error = GetLastError();
        if ((publish_error != ERROR_ACCESS_DENIED && publish_error != ERROR_SHARING_VIOLATION
                && publish_error != ERROR_LOCK_VIOLATION)
            || attempt == 4)
            break;
        Sleep(25u << attempt);
    }
    if (!published) {
        const auto error = std::error_code(publish_error, std::system_category());
        if (clear_readonly && !SetFileAttributesW(to.c_str(), original_attributes))
            LOG_ERROR("PFS: cannot restore file attributes for '{}': {}", to,
                std::system_category().message(GetLastError()));
        throw fs::filesystem_error("PFS: cannot publish file", from, to, error);
    }
    if (clear_readonly && !SetFileAttributesW(to.c_str(), original_attributes))
        throw fs::filesystem_error("PFS: cannot restore published file attributes", to,
            std::error_code(GetLastError(), std::system_category()));
#else
    fs::rename(from, to);
#endif
    sync_directory(to.parent_path());
    if (from.parent_path() != to.parent_path())
        sync_directory(from.parent_path());
}

static void write_file(const fs::path &path, std::span<const uint8_t> data) {
    const auto status = fs::symlink_status(path);
    if (fs::exists(status) && !fs::is_regular_file(status))
        throw std::runtime_error("PFS: invalid transaction file");
    {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        if (!output || (!data.empty() && !output.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()))))
            throw std::runtime_error("PFS: cannot write transaction file");
        output.flush();
        if (!output)
            throw std::runtime_error("PFS: cannot flush transaction file");
        output.close();
        if (!output)
            throw std::runtime_error("PFS: cannot close transaction file");
    }
    sync_file(path);
}

static std::vector<uint8_t> read_file(const fs::path &path, uint64_t maximum) {
    if (!fs::is_regular_file(fs::symlink_status(path)))
        throw std::runtime_error("PFS: transaction input is not a regular file");
    const auto size = fs::file_size(path);
    if (size > maximum)
        throw std::runtime_error("PFS: transaction input too large");
    std::vector<uint8_t> result(static_cast<size_t>(size));
    std::ifstream input(path, std::ios::binary);
    if (!input || (!result.empty() && !input.read(reinterpret_cast<char *>(result.data()), static_cast<std::streamsize>(result.size()))))
        throw std::runtime_error("PFS: cannot read transaction input");
    return result;
}

static std::optional<std::array<uint8_t, mac_size>> transaction_token(const Hash &key, std::span<const uint8_t> journal, uint8_t purpose) {
    std::vector<uint8_t> input;
    input.reserve(journal.size() + 1);
    input.push_back(purpose);
    input.insert(input.end(), journal.begin(), journal.end());
    return authenticate(key, input);
}

static bool remove_staged_directory(const fs::path &directory) {
    std::error_code error;
    const auto status = fs::symlink_status(directory, error);
    if (error && error != std::errc::no_such_file_or_directory) {
        LOG_ERROR("PFS: cannot inspect staged directory: {}", error.message());
        return false;
    }
    if (!fs::exists(status))
        return true;
    if (!fs::is_directory(status)) {
        LOG_ERROR("PFS: invalid staged directory");
        return false;
    }
    fs::directory_iterator iterator(directory, error);
    if (error) {
        LOG_ERROR("PFS: cannot enumerate staged directory: {}", error.message());
        return false;
    }
    for (const fs::directory_iterator end; iterator != end; iterator.increment(error)) {
        const auto &entry = *iterator;
        const auto entry_status = fs::symlink_status(entry.path(), error);
        if (error) {
            LOG_ERROR("PFS: cannot inspect staged directory entry: {}", error.message());
            return false;
        }
        if (entry.path().filename() != directory_marker || !fs::is_regular_file(entry_status)) {
            LOG_ERROR("PFS: unexpected staged directory contents");
            return false;
        }
    }
    if (error) {
        LOG_ERROR("PFS: cannot enumerate staged directory: {}", error.message());
        return false;
    }
    fs::remove(directory / directory_marker, error);
    if (error) {
        LOG_ERROR("PFS: cannot remove staged directory marker: {}", error.message());
        return false;
    }
    if (!fs::remove(directory, error)) {
        if (error)
            LOG_ERROR("PFS: cannot remove staged directory: {}", error.message());
        else
            LOG_ERROR("PFS: cannot remove staged directory");
        return false;
    }
    sync_directory(directory.parent_path());
    return true;
}

static bool finish_directory(const fs::path &directory, const fs::path &stage, std::span<const uint8_t> token, bool committed) {
    std::error_code error;
    const auto status = fs::symlink_status(directory, error);
    if (error && error != std::errc::no_such_file_or_directory) {
        LOG_ERROR("PFS: cannot inspect published directory: {}", error.message());
        return false;
    }
    if (!fs::exists(status)) {
        if (committed) {
            LOG_ERROR("PFS: committed directory is missing");
            return false;
        }
        return true;
    }
    if (!fs::is_directory(status)) {
        LOG_ERROR("PFS: invalid published directory");
        return false;
    }
    const auto marker = directory / directory_marker;
    const auto marker_status = fs::symlink_status(marker, error);
    if (error && error != std::errc::no_such_file_or_directory) {
        LOG_ERROR("PFS: cannot inspect directory transaction marker: {}", error.message());
        return false;
    }
    if (!fs::exists(marker_status)) {
        if (!committed) {
            LOG_ERROR("PFS: cannot identify directory to roll back");
            return false;
        }
        return true;
    }
    const auto actual = read_file(marker, mac_size);
    if (actual.size() != token.size() || CRYPTO_memcmp(actual.data(), token.data(), token.size()) != 0) {
        LOG_ERROR("PFS: invalid directory transaction marker");
        return false;
    }
    if (!committed) {
        fs::directory_iterator iterator(directory, error);
        if (error) {
            LOG_ERROR("PFS: cannot enumerate directory to roll back: {}", error.message());
            return false;
        }
        for (const fs::directory_iterator end; iterator != end; iterator.increment(error)) {
            if (iterator->path().filename() != directory_marker) {
                LOG_ERROR("PFS: directory to roll back is not empty");
                return false;
            }
        }
        if (error) {
            LOG_ERROR("PFS: cannot enumerate directory to roll back: {}", error.message());
            return false;
        }
        publish_directory(directory, stage);
        return remove_staged_directory(stage);
    }
    fs::remove(marker, error);
    if (error) {
        LOG_ERROR("PFS: cannot remove directory transaction marker: {}", error.message());
        return false;
    }
    sync_directory(directory);
    return true;
}

static std::string safe_path(const fs::path &relative) {
    if (relative.empty() || relative.has_root_path())
        throw std::runtime_error("PFS: invalid transaction path");
    const auto utf8 = relative.generic_u8string();
    std::string name(utf8.begin(), utf8.end());
    if (name.size() > 255)
        throw std::runtime_error("PFS: transaction path too long");
    for (const auto &part : relative) {
        const auto text = part.generic_u8string();
        if (text.empty() || text == u8"." || text == u8".." || text.back() == u8'.')
            throw std::runtime_error("PFS: invalid transaction path component");
        for (const auto ch : text) {
            if (!((ch >= u8'a' && ch <= u8'z') || (ch >= u8'A' && ch <= u8'Z')
                    || (ch >= u8'0' && ch <= u8'9') || ch == u8'.' || ch == u8'_' || ch == u8'-'))
                throw std::runtime_error("PFS: unsupported transaction path component");
        }
        std::string base(text.begin(), text.end());
        base = base.substr(0, base.find('.'));
        std::transform(base.begin(), base.end(), base.begin(), [](unsigned char ch) { return ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch; });
        if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL"
            || (base.size() == 4 && (base.starts_with("COM") || base.starts_with("LPT")) && base[3] >= '1' && base[3] <= '9'))
            throw std::runtime_error("PFS: reserved transaction path component");
    }
    std::string upper = name;
    std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char ch) { return ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch; });
    if (upper == "SCE_SYS/SEALEDKEY" || upper.starts_with("SCE_PFS/.VITA3K-TRANSACTION")
        || (upper.starts_with("SCE_PFS/") && upper != "SCE_PFS/FILES.DB" && !upper.starts_with("SCE_PFS/ICV.DB/")))
        throw std::runtime_error("PFS: protected transaction path");
    return name;
}

static std::optional<fs::path> checked_target(const fs::path &root, const fs::path &relative, bool directory = false, bool allow_other = false) {
    safe_path(relative);
    const auto root_status = transaction_status(root);
    if (!root_status)
        return std::nullopt;
    if (!fs::is_directory(*root_status)) {
        LOG_ERROR("PFS: invalid savedata root");
        return std::nullopt;
    }
    fs::path current = root;
    for (const auto &part : relative.parent_path()) {
        current /= part;
        const auto status = transaction_status(current);
        if (!status)
            return std::nullopt;
        if (!fs::is_directory(*status)) {
            LOG_ERROR("PFS: invalid transaction parent");
            return std::nullopt;
        }
    }
    current /= relative.filename();
    const auto status = transaction_status(current);
    if (!status)
        return std::nullopt;
    if (!allow_other && fs::exists(*status) && !(directory ? fs::is_directory(*status) : fs::is_regular_file(*status))) {
        LOG_ERROR("PFS: invalid transaction target");
        return std::nullopt;
    }
    return current;
}

static void append_number(std::vector<uint8_t> &out, uint64_t number, size_t count) {
    for (size_t i = 0; i < count; ++i)
        out.push_back(static_cast<uint8_t>(number >> (8 * i)));
}

static std::optional<uint64_t> take_number(std::span<const uint8_t> data, size_t &offset, size_t count) {
    if (offset > data.size() || count > data.size() - offset) {
        LOG_ERROR("PFS: truncated transaction journal");
        return std::nullopt;
    }
    uint64_t value = 0;
    for (size_t i = 0; i < count; ++i)
        value |= uint64_t(data[offset++]) << (8 * i);
    return value;
}

static std::optional<std::array<uint8_t, mac_size>> authenticate(const Hash &key, std::span<const uint8_t> data) {
    std::array<uint8_t, mac_size> result{};
    unsigned int length = 0;
    if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), data.data(), data.size(), result.data(), &length)
        || length != result.size()) {
        LOG_ERROR("PFS: cannot authenticate transaction journal");
        return std::nullopt;
    }
    return result;
}

static bool clean_journal(const fs::path &directory) {
    std::error_code error;
    fs::directory_iterator iterator(directory, error);
    if (error) {
        LOG_ERROR("PFS: cannot enumerate transaction journal: {}", error.message());
        return false;
    }
    for (const fs::directory_iterator end; iterator != end; iterator.increment(error)) {
        const auto &entry = *iterator;
        const auto name = entry.path().filename();
        const auto status = fs::symlink_status(entry.path(), error);
        if (error) {
            LOG_ERROR("PFS: cannot inspect transaction journal entry: {}", error.message());
            return false;
        }
        if ((name != "journal" && name != "journal.tmp" && name != "output.tmp" && name != "commit" && name != "commit.tmp")
            || !fs::is_regular_file(status)) {
            LOG_ERROR("PFS: unexpected transaction journal contents");
            return false;
        }
    }
    if (error) {
        LOG_ERROR("PFS: cannot enumerate transaction journal: {}", error.message());
        return false;
    }
    for (const auto *name : { "journal.tmp", "output.tmp", "journal", "commit.tmp", "commit" }) {
        fs::remove(directory / name, error);
        if (error) {
            LOG_ERROR("PFS: cannot remove transaction journal entry: {}", error.message());
            return false;
        }
        sync_directory(directory);
    }
    if (!fs::remove(directory, error)) {
        if (error)
            LOG_ERROR("PFS: cannot remove transaction journal directory: {}", error.message());
        else
            LOG_ERROR("PFS: cannot remove transaction journal directory");
        return false;
    }
    sync_directory(directory.parent_path());
    return true;
}

static bool restore_file(const fs::path &journal, const fs::path &target, const std::optional<std::vector<uint8_t>> &data) {
    if (!data) {
        std::error_code error;
        fs::remove(target, error);
        if (error) {
            LOG_ERROR("PFS: cannot remove transaction target: {}", error.message());
            return false;
        }
        sync_directory(target.parent_path());
        return true;
    }
    const auto temporary = journal / "output.tmp";
    write_file(temporary, *data);
    replace_file(temporary, target);
    return true;
}

static std::optional<std::vector<uint8_t>> make_backup(const fs::path &root, const Hash &key, std::span<const SavedataChange> changes,
    const std::optional<fs::path> &directory, bool removal = false) {
    if (changes.empty() || changes.size() > 3) {
        LOG_ERROR("PFS: invalid transaction size");
        return std::nullopt;
    }
    const auto pfs = root / "sce_pfs";
    const auto root_status = transaction_status(root);
    const auto pfs_status = transaction_status(pfs);
    if (!root_status || !pfs_status)
        return std::nullopt;
    if (!fs::is_directory(*root_status) || !fs::is_directory(*pfs_status)) {
        LOG_ERROR("PFS: invalid transaction directory");
        return std::nullopt;
    }
    const auto &header = removal ? removal_magic : directory ? directory_magic
                                                             : magic;
    std::vector<uint8_t> backup(header.begin(), header.end());
    if (directory) {
        validate_savedata_directory_path(*directory);
        const auto name = safe_path(*directory);
        const auto target = checked_target(root, *directory, true);
        if (!target)
            return std::nullopt;
        const auto status = transaction_status(*target);
        if (!status)
            return std::nullopt;
        if (removal) {
            std::error_code error;
            const bool empty = fs::is_directory(*status) && fs::is_empty(*target, error);
            if (error) {
                LOG_ERROR("PFS: cannot inspect savedata directory: {}", error.message());
                return std::nullopt;
            }
            if (!empty) {
                LOG_ERROR("PFS: savedata directory is missing or not empty");
                return std::nullopt;
            }
        } else if (fs::exists(*status)) {
            LOG_ERROR("PFS: savedata directory already exists");
            return std::nullopt;
        }
        append_number(backup, name.size(), 4);
        backup.insert(backup.end(), name.begin(), name.end());
    }
    append_number(backup, changes.size(), 4);
    std::set<std::string> paths;
    for (const auto &change : changes) {
        const auto name = safe_path(change.path);
        auto folded = name;
        std::transform(folded.begin(), folded.end(), folded.begin(), [](unsigned char ch) { return ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch; });
        if (!paths.insert(folded).second || (change.data && change.data->size() > max_file_size)) {
            LOG_ERROR("PFS: invalid transaction change");
            return std::nullopt;
        }
        const auto target = checked_target(root, change.path);
        if (!target)
            return std::nullopt;
        const auto status = transaction_status(*target);
        if (!status)
            return std::nullopt;
        const bool exists = fs::exists(*status);
        const auto original = exists ? read_file(*target, max_file_size) : std::vector<uint8_t>{};
        append_number(backup, name.size(), 4);
        backup.insert(backup.end(), name.begin(), name.end());
        append_number(backup, exists, 1);
        append_number(backup, original.size(), 8);
        backup.insert(backup.end(), original.begin(), original.end());
    }
    const auto mac = authenticate(key, backup);
    if (!mac)
        return std::nullopt;
    backup.insert(backup.end(), mac->begin(), mac->end());
    return backup;
}
void validate_savedata_directory_path(const fs::path &directory) {
    auto folded = safe_path(directory);
    std::transform(folded.begin(), folded.end(), folded.begin(), [](unsigned char ch) { return ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch; });
    if (folded == "SCE_PFS" || folded.starts_with("SCE_PFS/"))
        throw std::runtime_error("PFS: cannot create a directory inside PFS metadata");
    for (const auto &part : directory) {
        if (part.generic_u8string().size() >= 64)
            throw std::runtime_error("PFS: savedata directory name too long");
    }
}

bool publish_savedata_transaction(const fs::path &root, const Hash &key,
    std::span<const SavedataChange> changes) try {
    const auto backup = make_backup(root, key, changes, std::nullopt);
    if (!backup)
        return false;
    const auto pfs = root / "sce_pfs";
    const auto journal = pfs / ".vita3k-transaction";
    if (!create_transaction_directory(journal, "PFS: cannot create transaction directory; recovery may be required"))
        return false;
    sync_directory(pfs);
    write_file(journal / "journal.tmp", *backup);
    replace_file(journal / "journal.tmp", journal / "journal");
    for (const auto &change : changes) {
        const auto target = checked_target(root, change.path);
        if (!target)
            return false;
        if (!restore_file(journal, *target, change.data))
            return false;
    }
    return clean_journal(journal);
} catch (const std::exception &error) {
    LOG_ERROR("PFS: cannot publish transaction: {}", error.what());
    return false;
}

bool publish_savedata_directory_transaction(const fs::path &root, const Hash &key,
    const fs::path &directory, std::span<const SavedataChange> changes) try {
    const auto backup = make_backup(root, key, changes, directory);
    if (!backup)
        return false;
    const auto pfs = root / "sce_pfs";
    const auto journal = pfs / ".vita3k-transaction";
    if (!create_transaction_directory(journal, "PFS: cannot create transaction directory; recovery may be required"))
        return false;
    sync_directory(pfs);
    write_file(journal / "journal.tmp", *backup);
    replace_file(journal / "journal.tmp", journal / "journal");
    const auto token = transaction_token(key, *backup, 'D');
    if (!token)
        return false;
    const auto stage = journal / "directory.tmp";
    if (!create_transaction_directory(stage, "PFS: cannot stage directory"))
        return false;
    sync_directory(journal);
    write_file(stage / directory_marker, *token);
    sync_directory(stage);
    const auto target = checked_target(root, directory, true);
    if (!target)
        return false;
    publish_directory(stage, *target);
    for (const auto &change : changes) {
        const auto change_target = checked_target(root, change.path);
        if (!change_target)
            return false;
        if (!restore_file(journal, *change_target, change.data))
            return false;
    }
    const auto committed = transaction_token(key, *backup, 'C');
    if (!committed)
        return false;
    write_file(journal / "commit.tmp", *committed);
    replace_file(journal / "commit.tmp", journal / "commit");
    const auto published = checked_target(root, directory, true);
    if (!published)
        return false;
    if (!finish_directory(*published, stage, *token, true))
        return false;
    return clean_journal(journal);
} catch (const std::exception &error) {
    LOG_ERROR("PFS: cannot publish directory transaction: {}", error.what());
    return false;
}

bool publish_savedata_directory_removal(const fs::path &root, const Hash &key,
    const fs::path &directory, std::span<const SavedataChange> changes) try {
    const auto backup = make_backup(root, key, changes, directory, true);
    if (!backup)
        return false;
    const auto pfs = root / "sce_pfs";
    const auto journal = pfs / ".vita3k-transaction";
    if (!create_transaction_directory(journal, "PFS: cannot create transaction directory; recovery may be required"))
        return false;
    sync_directory(pfs);
    write_file(journal / "journal.tmp", *backup);
    replace_file(journal / "journal.tmp", journal / "journal");
    const auto target = checked_target(root, directory, true);
    if (!target)
        return false;
    const auto target_status = transaction_status(*target);
    if (!target_status)
        return false;
    std::error_code error;
    const bool empty = fs::is_directory(*target_status) && fs::is_empty(*target, error);
    if (error) {
        LOG_ERROR("PFS: cannot inspect savedata directory: {}", error.message());
        return false;
    }
    if (!empty) {
        LOG_ERROR("PFS: savedata directory is missing or not empty");
        return false;
    }
    const auto stage = journal / "directory.tmp";
    publish_directory(*target, stage);
    for (const auto &change : changes) {
        const auto change_target = checked_target(root, change.path);
        if (!change_target)
            return false;
        if (!restore_file(journal, *change_target, change.data))
            return false;
    }
    const auto committed = transaction_token(key, *backup, 'C');
    if (!committed)
        return false;
    write_file(journal / "commit.tmp", *committed);
    replace_file(journal / "commit.tmp", journal / "commit");
    if (!remove_staged_directory(stage))
        return false;
    return clean_journal(journal);
} catch (const std::exception &error) {
    LOG_ERROR("PFS: cannot publish directory removal: {}", error.what());
    return false;
}

bool recover_savedata_transaction(const fs::path &root, const Hash &key) try {
    const auto pfs = root / "sce_pfs";
    const auto root_status = transaction_status(root);
    const auto pfs_status = transaction_status(pfs);
    if (!root_status || !pfs_status)
        return false;
    if (!fs::is_directory(*root_status) || !fs::is_directory(*pfs_status)) {
        LOG_ERROR("PFS: invalid transaction directory");
        return false;
    }
    const auto journal = pfs / ".vita3k-transaction";
    const auto status = transaction_status(journal);
    if (!status)
        return false;
    if (!fs::exists(*status))
        return true;
    if (!fs::is_directory(*status)) {
        LOG_ERROR("PFS: invalid transaction journal");
        return false;
    }
    const auto file = journal / "journal";
    const auto file_status = transaction_status(file);
    if (!file_status)
        return false;
    if (!fs::exists(*file_status)) {
        return clean_journal(journal);
    }
    const auto bytes = read_file(file, max_journal_size);
    if (bytes.size() < magic.size() + 4 + mac_size) {
        LOG_ERROR("PFS: invalid transaction journal header");
        return false;
    }
    const bool removal = std::equal(removal_magic.begin(), removal_magic.end(), bytes.begin());
    const bool is_directory = removal || std::equal(directory_magic.begin(), directory_magic.end(), bytes.begin());
    if (!is_directory && !std::equal(magic.begin(), magic.end(), bytes.begin())) {
        LOG_ERROR("PFS: invalid transaction journal header");
        return false;
    }
    const std::span<const uint8_t> content(bytes.data(), bytes.size() - mac_size);
    const auto mac = authenticate(key, content);
    if (!mac)
        return false;
    if (CRYPTO_memcmp(mac->data(), bytes.data() + content.size(), mac->size()) != 0) {
        LOG_ERROR("PFS: transaction journal authentication failed");
        return false;
    }
    size_t offset = magic.size();
    std::optional<fs::path> directory;
    if (is_directory) {
        const auto length = take_number(content, offset, 4);
        if (!length || *length == 0 || *length > 255 || *length > content.size() - offset) {
            LOG_ERROR("PFS: invalid directory journal path");
            return false;
        }
        const std::string name(reinterpret_cast<const char *>(content.data() + offset), static_cast<size_t>(*length));
        offset += static_cast<size_t>(*length);
        directory = fs::path(std::u8string(name.begin(), name.end()));
        if (!checked_target(root, *directory, true, true))
            return false;
    }
    const auto count = take_number(content, offset, 4);
    if (!count || *count == 0 || *count > 3) {
        LOG_ERROR("PFS: invalid transaction journal count");
        return false;
    }
    std::vector<SavedataChange> originals;
    std::set<std::string> paths;
    for (uint64_t i = 0; i < *count; ++i) {
        const auto length = take_number(content, offset, 4);
        if (!length || *length == 0 || *length > 255 || *length > content.size() - offset) {
            LOG_ERROR("PFS: invalid transaction journal path");
            return false;
        }
        std::string name(reinterpret_cast<const char *>(content.data() + offset), static_cast<size_t>(*length));
        offset += static_cast<size_t>(*length);
        auto folded = name;
        std::transform(folded.begin(), folded.end(), folded.begin(), [](unsigned char ch) { return ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch; });
        if (!paths.insert(folded).second) {
            LOG_ERROR("PFS: duplicate transaction journal path");
            return false;
        }
        const fs::path relative(std::u8string(name.begin(), name.end()));
        if (!checked_target(root, relative))
            return false;
        const auto exists = take_number(content, offset, 1);
        const auto size = take_number(content, offset, 8);
        if (!exists || !size || *exists > 1 || *size > max_file_size || *size > content.size() - offset || (!*exists && *size != 0)) {
            LOG_ERROR("PFS: invalid transaction journal entry");
            return false;
        }
        std::optional<std::vector<uint8_t>> original;
        if (*exists)
            original.emplace(content.begin() + offset, content.begin() + offset + static_cast<size_t>(*size));
        offset += static_cast<size_t>(*size);
        originals.push_back({ relative, std::move(original) });
    }
    if (offset != content.size()) {
        LOG_ERROR("PFS: invalid transaction journal length");
        return false;
    }
    bool committed = false;
    const auto commit_status = directory ? transaction_status(journal / "commit") : std::optional<fs::file_status>{};
    if (directory && !commit_status)
        return false;
    if (directory && fs::exists(*commit_status)) {
        const auto expected = transaction_token(key, bytes, 'C');
        if (!expected)
            return false;
        const auto actual = read_file(journal / "commit", mac_size);
        if (actual.size() != expected->size() || CRYPTO_memcmp(actual.data(), expected->data(), expected->size()) != 0) {
            LOG_ERROR("PFS: invalid directory commit marker");
            return false;
        }
        committed = true;
    }
    if (!committed) {
        for (const auto &original : originals) {
            const auto target = checked_target(root, original.path);
            if (!target)
                return false;
            if (!restore_file(journal, *target, original.data))
                return false;
        }
    }
    if (directory) {
        const auto stage = journal / "directory.tmp";
        const auto staged = transaction_status(stage);
        if (!staged)
            return false;
        if (removal) {
            if (fs::exists(*staged)) {
                std::error_code error;
                const bool empty = fs::is_directory(*staged) && fs::is_empty(stage, error);
                if (error) {
                    LOG_ERROR("PFS: cannot inspect staged directory removal: {}", error.message());
                    return false;
                }
                if (!empty) {
                    LOG_ERROR("PFS: invalid staged directory removal");
                    return false;
                }
                if (committed) {
                    if (!remove_staged_directory(stage))
                        return false;
                } else {
                    const auto target = checked_target(root, *directory, true, true);
                    if (!target)
                        return false;
                    publish_directory(stage, *target);
                }
            } else if (!committed) {
                const auto target = checked_target(root, *directory, true);
                if (!target)
                    return false;
                const auto target_status = transaction_status(*target);
                if (!target_status)
                    return false;
                if (!fs::is_directory(*target_status)) {
                    LOG_ERROR("PFS: directory to restore is missing");
                    return false;
                }
            }
        } else if (fs::exists(*staged)) {
            if (committed) {
                LOG_ERROR("PFS: committed directory remains staged");
                return false;
            }
            if (!remove_staged_directory(stage))
                return false;
        } else {
            const auto token = transaction_token(key, bytes, 'D');
            if (!token)
                return false;
            const auto target = checked_target(root, *directory, true);
            if (!target)
                return false;
            if (!finish_directory(*target, stage, *token, committed))
                return false;
        }
    }
    return clean_journal(journal);
} catch (const std::exception &error) {
    LOG_ERROR("PFS: cannot recover transaction: {}", error.what());
    return false;
}

} // namespace pfsmgr::detail

namespace pfsmgr {

static std::string random_stage_name(const char *prefix) {
    std::array<uint8_t, 16> random{};
    if (RAND_bytes(random.data(), static_cast<int>(random.size())) != 1)
        throw std::runtime_error("PFS: cannot generate temporary name");
    std::ostringstream name;
    name << prefix << std::hex << std::setfill('0');
    for (const auto byte : random)
        name << std::setw(2) << static_cast<unsigned>(byte);
    return name.str();
}

static OpenPsId read_open_psid(const std::filesystem::path &directory) {
    namespace fs = std::filesystem;
    if (!fs::is_directory(fs::symlink_status(directory)))
        throw std::runtime_error("PFS: invalid emulated identity directory");
    const auto bytes = detail::read_file(directory / "openpsid", OpenPsId{}.size());
    if (bytes.size() != OpenPsId{}.size())
        throw std::runtime_error("PFS: invalid emulated OpenPSID size");
    OpenPsId id{};
    std::copy(bytes.begin(), bytes.end(), id.begin());
    return id;
}

static std::vector<uint8_t> build_savedata_sfo(const SavedataMetadata &metadata) {
    if (metadata.directory.empty() || metadata.directory.size() > 62
        || metadata.directory == "." || metadata.directory == ".."
        || metadata.directory.find_first_of("\\/:") != std::string::npos
        || metadata.directory.find('\0') != std::string::npos
        || metadata.title_id.empty() || metadata.title_id.size() > 11
        || metadata.title_id.find('\0') != std::string::npos)
        throw std::runtime_error("PFS: invalid savedata SFO metadata");

    const auto put16 = [](std::vector<uint8_t> &out, size_t offset, uint16_t value) {
        for (size_t i = 0; i < 2; ++i)
            out[offset + i] = static_cast<uint8_t>(value >> (8 * i));
    };
    const auto put32 = [](std::vector<uint8_t> &out, size_t offset, uint32_t value) {
        for (size_t i = 0; i < 4; ++i)
            out[offset + i] = static_cast<uint8_t>(value >> (8 * i));
    };
    std::array<uint8_t, 1024> params{};
    params[0] = 1;
    std::copy(metadata.open_psid.begin(), metadata.open_psid.end(), params.begin() + 4);
    params[24] = 1;
    std::copy(metadata.title_id.begin(), metadata.title_id.end(), params.begin() + 40);
    params[72] = 1;
    const std::string parent = "/" + metadata.directory;
    const std::array<uint8_t, 8> zero{};
    const std::array<uint8_t, 4> category{ 's', 'd', 0, 0 };
    const std::array<uint8_t, 8> version{ '0', '.', '0', '0', 0, 0, 0, 0 };
    const auto parent_bytes = std::span(reinterpret_cast<const uint8_t *>(parent.c_str()), parent.size() + 1);
    struct Field {
        const char *name;
        uint16_t format;
        uint32_t size;
        std::span<const uint8_t> value;
    };
    const std::array fields{
        Field{ "ACCOUNT_ID", 4, 8, metadata.account_id },
        Field{ "ATTRIBUTE", 0x0404, 4, std::span(zero).first(4) },
        Field{ "CATEGORY", 0x0204, 4, std::span(category).first(3) },
        Field{ "DETAIL", 0x0204, 1024, std::span(zero).first(1) },
        Field{ "PARAMS", 4, 1024, params },
        Field{ "PARENT_DIRECTORY", 0x0204, 64, parent_bytes },
        Field{ "SAVEDATA_VER", 0x0204, 8, std::span(version).first(6) },
        Field{ "TITLE", 0x0204, 128, std::span(zero).first(1) }
    };
    constexpr size_t header_size = 20;
    constexpr size_t entry_size = 16;
    const size_t key_start = header_size + fields.size() * entry_size;
    size_t key_bytes = 0;
    size_t data_bytes = 0;
    for (const auto &field : fields) {
        key_bytes += std::char_traits<char>::length(field.name) + 1;
        data_bytes += field.size;
    }
    const size_t data_start = (key_start + key_bytes + 3) & ~size_t{ 3 };
    std::vector<uint8_t> result(data_start + data_bytes);
    put32(result, 0, 0x46535000);
    put32(result, 4, 0x101);
    put32(result, 8, static_cast<uint32_t>(key_start));
    put32(result, 12, static_cast<uint32_t>(data_start));
    put32(result, 16, static_cast<uint32_t>(fields.size()));
    size_t key_offset = 0;
    size_t data_offset = 0;
    for (size_t i = 0; i < fields.size(); ++i) {
        const auto &field = fields[i];
        const auto name_size = std::char_traits<char>::length(field.name) + 1;
        const auto entry = header_size + i * entry_size;
        put16(result, entry, static_cast<uint16_t>(key_offset));
        put16(result, entry + 2, field.format);
        put32(result, entry + 4, static_cast<uint32_t>(field.value.size()));
        put32(result, entry + 8, field.size);
        put32(result, entry + 12, static_cast<uint32_t>(data_offset));
        std::copy_n(field.name, name_size, result.begin() + key_start + key_offset);
        std::copy(field.value.begin(), field.value.end(), result.begin() + data_start + data_offset);
        key_offset += name_size;
        data_offset += field.size;
    }
    return result;
}

static std::mutex identity_mutex;

static std::filesystem::path identity_directory(const std::filesystem::path &ux0) {
    namespace fs = std::filesystem;
    if (!fs::is_directory(fs::symlink_status(ux0)))
        throw std::runtime_error("PFS: invalid emulated identity location");
    auto directory = ux0;
    for (const auto *component : { "data", "vita3k" }) {
        directory /= component;
        if (!fs::exists(fs::symlink_status(directory)) && fs::create_directory(directory))
            detail::sync_directory(directory.parent_path());
        if (!fs::is_directory(fs::symlink_status(directory)))
            throw std::runtime_error("PFS: invalid emulated identity directory");
    }
    return directory;
}

static OpenPsId decode_open_psid(std::span<const uint8_t> bytes) {
    if (bytes.size() != OpenPsId{}.size() && bytes.size() != OpenPsId{}.size() + AccountId{}.size())
        throw std::runtime_error("PFS: invalid savedata OpenPSID size");
    OpenPsId open_psid{};
    std::copy_n(bytes.begin(), open_psid.size(), open_psid.begin());
    if (std::ranges::all_of(open_psid, [](uint8_t byte) { return byte == 0; }))
        throw std::runtime_error("PFS: invalid savedata OpenPSID");
    return open_psid;
}

static OpenPsId read_open_psid_file(const std::filesystem::path &path) {
    return decode_open_psid(detail::read_file(path, OpenPsId{}.size() + AccountId{}.size()));
}

static std::array<uint8_t, 16> encode_open_psid(const OpenPsId &open_psid) {
    return open_psid;
}

static void publish_identity_file(const std::filesystem::path &directory, const std::filesystem::path &target, std::span<const uint8_t> bytes, bool replace = false) {
    namespace fs = std::filesystem;
    const auto temporary = directory / random_stage_name("identity-new-");
    if (fs::exists(fs::symlink_status(temporary)))
        throw std::runtime_error("PFS: identity staging file already exists");
    try {
        detail::write_file(temporary, bytes);
        if (replace)
            detail::replace_file(temporary, target);
        else
            detail::publish_directory(temporary, target);
    } catch (const std::exception &) {
        std::error_code error;
        fs::remove(temporary, error);
        if (error)
            throw std::system_error(error, "PFS: cannot remove staged identity");
        throw;
    }
}

static std::optional<PendingOpenPsId> pending_identity(const std::filesystem::path &ux0, const std::filesystem::path &directory) {
    namespace fs = std::filesystem;
    const auto pending = directory / "identity-pending";
    if (fs::exists(fs::symlink_status(pending))) {
        const auto bytes = detail::read_file(pending, 25);
        if (bytes.size() == OpenPsId{}.size())
            return PendingOpenPsId{ decode_open_psid(bytes), false };
        if (bytes.size() == OpenPsId{}.size() + 1 && bytes.back() == 1)
            return PendingOpenPsId{ decode_open_psid(std::span(bytes).first(OpenPsId{}.size())), true };
        if (bytes.size() == OpenPsId{}.size() + AccountId{}.size())
            return PendingOpenPsId{ decode_open_psid(bytes), false };
        if (bytes.size() == OpenPsId{}.size() + AccountId{}.size() + 1 && bytes.back() == 1)
            return PendingOpenPsId{ decode_open_psid(std::span(bytes).first(OpenPsId{}.size() + AccountId{}.size())), true };
        throw std::runtime_error("PFS: invalid pending savedata OpenPSID");
    }
    const auto legacy = ux0 / ".vita3k-console-identity" / "savedata-identity";
    if (!fs::exists(fs::symlink_status(directory / "openpsid.bin")) && fs::exists(fs::symlink_status(legacy))) {
        if (!fs::is_directory(fs::symlink_status(legacy.parent_path())))
            throw std::runtime_error("PFS: invalid legacy identity directory");
        const auto open_psid = read_open_psid_file(legacy);
        publish_identity_file(directory, pending, encode_open_psid(open_psid));
        return PendingOpenPsId{ open_psid, false };
    }
    return std::nullopt;
}
std::optional<PendingOpenPsId> pending_open_psid(const std::filesystem::path &ux0) {
    const std::lock_guard lock(identity_mutex);
    return pending_identity(ux0, identity_directory(ux0));
}

std::optional<OpenPsId> generate_open_psid() {
    OpenPsId id{};
    do {
        if (RAND_bytes(id.data(), static_cast<int>(id.size())) != 1) {
            LOG_ERROR("PFS: cannot generate emulated OpenPSID");
            return std::nullopt;
        }
    } while (std::ranges::all_of(id, [](uint8_t byte) { return byte == 0; }));
    return id;
}

static void set_console_id_product_fields(ConsoleId &id, int product_code, uint16_t product_sub_code) {
    if (product_code < 0x0103 || product_code > 0x010D)
        throw std::runtime_error("PFS: invalid Console ID region code");

    id.bytes[0] = 0;
    id.bytes[1] = 0;
    id.bytes[2] = 0;
    id.bytes[3] = 1;
    id.bytes[4] = static_cast<uint8_t>(product_code >> 8);
    id.bytes[5] = static_cast<uint8_t>(product_code);
    id.bytes[6] = static_cast<uint8_t>(product_sub_code >> 8);
    id.bytes[7] = static_cast<uint8_t>(product_sub_code);
    // The upper two bits are the serial high bits; the lower six encode the factory code.
    id.bytes[8] = static_cast<uint8_t>((id.bytes[8] & 0xC0) | 0x0C);
}

std::optional<ConsoleId> generate_console_id(int product_code, uint16_t product_sub_code) {
    ConsoleId id{};
    if (RAND_bytes(id.bytes.data() + 8, static_cast<int>(id.bytes.size() - 8)) != 1) {
        LOG_ERROR("PFS: cannot generate emulated Console ID");
        return std::nullopt;
    }
    set_console_id_product_fields(id, product_code, product_sub_code);
    return id;
}

ConsoleId get_or_create_console_id(const std::filesystem::path &ux0, int product_code, uint16_t product_sub_code) {
    namespace fs = std::filesystem;
    const std::lock_guard lock(identity_mutex);
    const auto directory = identity_directory(ux0);
    const auto target = directory / "consoleid.bin";
    if (fs::exists(fs::symlink_status(target))) {
        const auto bytes = detail::read_file(target, ConsoleId{}.bytes.size());
        if (bytes.size() != ConsoleId{}.bytes.size())
            throw std::runtime_error("PFS: invalid emulated Console ID size");
        ConsoleId id{};
        std::copy(bytes.begin(), bytes.end(), id.bytes.begin());
        if (std::ranges::all_of(id.bytes, [](uint8_t byte) { return byte == 0; }))
            throw std::runtime_error("PFS: invalid emulated Console ID");
        const auto previous = id;
        set_console_id_product_fields(id, product_code, product_sub_code);
        if (id.bytes != previous.bytes)
            publish_identity_file(directory, target, id.bytes, true);
        return id;
    }
    const auto generated = generate_console_id(product_code, product_sub_code);
    if (!generated)
        throw std::runtime_error("PFS: cannot generate emulated Console ID");
    publish_identity_file(directory, target, generated->bytes);
    return *generated;
}

void reset_console_id(const std::filesystem::path &ux0, int product_code, uint16_t product_sub_code) {
    namespace fs = std::filesystem;
    const std::lock_guard lock(identity_mutex);
    const auto directory = identity_directory(ux0);
    const auto generated = generate_console_id(product_code, product_sub_code);
    if (!generated)
        throw std::runtime_error("PFS: cannot generate emulated Console ID");
    const auto target = directory / "consoleid.bin";
    publish_identity_file(directory, target, generated->bytes, fs::exists(fs::symlink_status(target)));
}

OpenPsId get_or_create_open_psid(const std::filesystem::path &ux0) {
    namespace fs = std::filesystem;
    const std::lock_guard lock(identity_mutex);
    const auto directory = identity_directory(ux0);
    if (pending_identity(ux0, directory))
        throw std::runtime_error("PFS: savedata OpenPSID transaction requires recovery");
    const auto target = directory / "openpsid.bin";
    if (fs::exists(fs::symlink_status(target))) {
        const auto bytes = detail::read_file(target, OpenPsId{}.size());
        if (bytes.size() != OpenPsId{}.size())
            throw std::runtime_error("PFS: invalid emulated OpenPSID size");
        OpenPsId id{};
        std::copy(bytes.begin(), bytes.end(), id.begin());
        return id;
    }
    const auto legacy = ux0 / ".vita3k-console-identity";
    OpenPsId id{};
    if (fs::exists(fs::symlink_status(legacy)))
        id = read_open_psid(legacy);
    else {
        const auto generated = generate_open_psid();
        if (!generated)
            throw std::runtime_error("PFS: cannot generate emulated OpenPSID");
        id = *generated;
    }
    publish_identity_file(directory, target, id);
    return id;
}

void stage_open_psid(const std::filesystem::path &ux0, const OpenPsId &open_psid, const OpenPsId &previous) {
    namespace fs = std::filesystem;
    if (std::ranges::all_of(open_psid, [](uint8_t byte) { return byte == 0; }))
        throw std::runtime_error("PFS: invalid savedata OpenPSID");
    const std::lock_guard lock(identity_mutex);
    const auto directory = identity_directory(ux0);
    if (pending_identity(ux0, directory))
        throw std::runtime_error("PFS: savedata identity transaction already pending");
    const auto backup = directory / random_stage_name("savedata-openpsid-backup-");
    if (fs::exists(fs::symlink_status(backup)))
        throw std::runtime_error("PFS: savedata identity backup already exists");
    detail::write_file(backup, encode_open_psid(previous));
    detail::sync_directory(directory);
    const auto encoded = encode_open_psid(open_psid);
    std::array<uint8_t, 17> pending{};
    std::copy(encoded.begin(), encoded.end(), pending.begin());
    pending.back() = 1;
    publish_identity_file(directory, directory / "identity-pending", pending);
}

void commit_open_psid(const std::filesystem::path &ux0) {
    namespace fs = std::filesystem;
    const std::lock_guard lock(identity_mutex);
    const auto directory = identity_directory(ux0);
    const auto pending = pending_identity(ux0, directory);
    if (!pending)
        throw std::runtime_error("PFS: no savedata OpenPSID transaction pending");
    publish_identity_file(directory, directory / "openpsid.bin", pending->open_psid, true);
    if (!fs::remove(directory / "identity-pending"))
        throw std::runtime_error("PFS: cannot remove completed identity transaction");
    detail::sync_directory(directory);
}

void create_initial_appmeta(const std::filesystem::path &root) {
    namespace fs = std::filesystem;
    const auto parent = root.parent_path();
    if (root.empty() || root.filename().empty() || !fs::is_directory(fs::symlink_status(parent)))
        throw std::runtime_error("PFS: invalid new appmeta location");
    if (fs::exists(fs::symlink_status(root)))
        throw std::runtime_error("PFS: appmeta already exists");

    const auto stage = parent / random_stage_name(".vita3k-new-");
    if (!fs::create_directory(stage))
        throw std::runtime_error("PFS: temporary appmeta directory already exists");
    try {
        const auto initial = prepare_initial_savedata();
        const auto pfs = stage / "sce_pfs";
        const auto icv = pfs / "icv.db";
        const auto sys = stage / "sce_sys";
        if (!fs::create_directory(pfs) || !fs::create_directory(icv) || !fs::create_directory(sys))
            throw std::runtime_error("PFS: cannot create initial appmeta directories");
        detail::write_file(pfs / "files.db", initial.files_db);
        detail::write_file(icv / "00000001.icv", initial.directory_icv);
        detail::write_file(icv / "00000002.icv", initial.sealedkey.icv);
        detail::write_file(sys / "sealedkey", initial.sealedkey.data);
        detail::sync_directory(icv);
        detail::sync_directory(pfs);
        detail::sync_directory(sys);
        detail::sync_directory(stage);

        const Layer verified(stage);
        const auto sealedkey = verified.read(fs::path("sce_sys") / "sealedkey");
        const auto directory_icv = detail::read_file(icv / "00000001.icv", initial.directory_icv.size());
        const auto directory = verified.find("sce_sys");
        if (!directory || directory->index != 1 || !(directory->attributes & 0x8000)
            || directory_icv.size() != initial.directory_icv.size()
            || !std::equal(directory_icv.begin(), directory_icv.end(), initial.directory_icv.begin())
            || !sealedkey || sealedkey->size() != 0x50
            || !std::equal(sealedkey->begin(), sealedkey->end(), initial.sealedkey.data.begin()))
            throw std::runtime_error("PFS: cannot verify initial appmeta");
        detail::publish_directory(stage, root);
    } catch (...) {
        std::error_code cleanup_error;
        for (const auto &path : { stage / "sce_sys" / "sealedkey",
                 stage / "sce_pfs" / "icv.db" / "00000002.icv", stage / "sce_pfs" / "icv.db" / "00000001.icv",
                 stage / "sce_pfs" / "files.db", stage / "sce_sys", stage / "sce_pfs" / "icv.db", stage / "sce_pfs", stage }) {
            std::error_code ec;
            fs::remove(path, ec);
            if (ec && !cleanup_error)
                cleanup_error = ec;
        }
        if (cleanup_error)
            std::throw_with_nested(std::runtime_error("PFS: temporary appmeta cleanup failed: " + cleanup_error.message()));
        throw;
    }
}

void create_savedata(const std::filesystem::path &root, const SavedataMetadata &metadata) {
    namespace fs = std::filesystem;
    const auto parent = root.parent_path();
    if (root.empty() || root.filename().empty() || !fs::is_directory(fs::symlink_status(parent)))
        throw std::runtime_error("PFS: invalid new savedata location");
    if (fs::exists(fs::symlink_status(root)))
        throw std::runtime_error("PFS: savedata already exists");

    const auto filename = root.filename().u8string();
    if (metadata.directory != std::string(filename.begin(), filename.end()))
        throw std::runtime_error("PFS: savedata SFO directory does not match target");
    const auto sfo = build_savedata_sfo(metadata);
    const auto stage = parent / random_stage_name(".vita3k-new-");
    if (!fs::create_directory(stage))
        throw std::runtime_error("PFS: temporary savedata directory already exists");
    try {
        const auto initial = prepare_initial_savedata();
        const auto key = unseal_savedata_key(std::span(initial.sealedkey.data).first(0x50));
        const auto sfo_file = encode_savedata_file(sfo, 3, 0x4006, key);
        const auto database = insert_savedata_file_table(initial.files_db,
            FileEntry{ 1, "PARAM.SFO", 3, 0x4006, sfo.size(), sfo_file.entry_hash }, derive_savedata_secret(key, 0));
        const auto pfs = stage / "sce_pfs";
        const auto icv = pfs / "icv.db";
        const auto sys = stage / "sce_sys";
        if (!fs::create_directory(pfs) || !fs::create_directory(icv) || !fs::create_directory(sys))
            throw std::runtime_error("PFS: cannot create initial savedata directories");
        detail::write_file(pfs / "files.db", database);
        detail::write_file(icv / "00000001.icv", initial.directory_icv);
        detail::write_file(icv / "00000002.icv", initial.sealedkey.icv);
        detail::write_file(icv / "00000003.icv", sfo_file.icv);
        detail::write_file(sys / "sealedkey", initial.sealedkey.data);
        detail::write_file(sys / "param.sfo", sfo_file.data);
        detail::sync_directory(icv);
        detail::sync_directory(pfs);
        detail::sync_directory(sys);
        detail::sync_directory(stage);
        const Layer verified(stage);
        const auto sealedkey = verified.read(fs::path("sce_sys") / "sealedkey");
        const auto verified_sfo = verified.read(fs::path("sce_sys") / "param.sfo");
        if (!sealedkey || sealedkey->size() != 0x50 || !verified_sfo || *verified_sfo != sfo)
            throw std::runtime_error("PFS: cannot verify initial savedata");
        detail::publish_directory(stage, root);
    } catch (const std::exception &error) {
        std::error_code cleanup_error;
        for (const auto &path : { stage / "sce_sys" / "param.sfo", stage / "sce_sys" / "sealedkey",
                 stage / "sce_pfs" / "icv.db" / "00000003.icv", stage / "sce_pfs" / "icv.db" / "00000002.icv",
                 stage / "sce_pfs" / "icv.db" / "00000001.icv", stage / "sce_pfs" / "files.db",
                 stage / "sce_sys", stage / "sce_pfs" / "icv.db", stage / "sce_pfs", stage }) {
            std::error_code ec;
            fs::remove(path, ec);
            if (ec && !cleanup_error)
                cleanup_error = ec;
        }
        if (cleanup_error)
            throw std::runtime_error(std::string(error.what()) + "; temporary savedata cleanup failed: " + cleanup_error.message());
        throw;
    }
}

namespace {
namespace fs = std::filesystem;

struct SavedataImportEntry {
    fs::path relative_path;
    bool directory;
    bool tracked;
};

static bool savedata_component_equal(const fs::path &component, std::string_view expected) {
    const auto name = component.u8string();
    if (name.size() != expected.size())
        return false;
    for (size_t i = 0; i < name.size(); ++i) {
        unsigned char actual = static_cast<unsigned char>(name[i]);
        unsigned char wanted = static_cast<unsigned char>(expected[i]);
        if (actual >= 'a' && actual <= 'z')
            actual -= 'a' - 'A';
        if (wanted >= 'a' && wanted <= 'z')
            wanted -= 'a' - 'A';
        if (actual != wanted)
            return false;
    }
    return true;
}

static std::string savedata_import_key(const fs::path &path) {
    const auto value = path.generic_u8string();
    std::string key;
    key.reserve(value.size());
    for (const char8_t character : value) {
        unsigned char ch = static_cast<unsigned char>(character);
        if (ch >= 'a' && ch <= 'z')
            ch -= 'a' - 'A';
        key.push_back(static_cast<char>(ch));
    }
    return key;
}

static bool is_savedata_system_file(const fs::path &path, std::string_view name) {
    return path.parent_path().parent_path().empty()
        && savedata_component_equal(path.parent_path().filename(), "sce_sys")
        && savedata_component_equal(path.filename(), name);
}

static bool is_reparse_point(const fs::path &path, const fs::file_status &status) {
    if (fs::is_symlink(status))
        return true;
#ifdef _WIN32
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES)
        throw fs::filesystem_error("PFS: cannot inspect savedata migration entry", path,
            std::error_code(GetLastError(), std::system_category()));
    return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    (void)path;
    return false;
#endif
}

static std::string savedata_migration_backup_prefix(const fs::path &root) {
    const auto name = root.filename().u8string();
    uint32_t hash = 2166136261u;
    for (const char8_t character : name) {
        hash ^= static_cast<uint8_t>(character);
        hash *= 16777619u;
    }
    std::ostringstream prefix;
    prefix << ".vita3k-savedata-backup-" << std::hex << std::setw(8) << std::setfill('0') << hash << '-';
    return prefix.str();
}

static void collect_savedata_import_entries(const fs::path &root, const Layer *source_layer,
    std::vector<SavedataImportEntry> &entries, std::set<std::string> &seen_paths, bool &has_untracked_entries) {
    const auto collect_directory = [&](auto &&self, const fs::path &relative_parent) -> void {
        for (const auto &candidate : fs::directory_iterator(root / relative_parent)) {
            const auto status = fs::symlink_status(candidate.path());
            if (is_reparse_point(candidate.path(), status))
                throw std::runtime_error("PFS: refusing to migrate a symbolic-link savedata entry");
            const auto relative = relative_parent / candidate.path().filename();
            if (relative_parent.empty() && savedata_component_equal(relative.filename(), "sce_pfs")) {
                if (!fs::exists(fs::symlink_status(root / "sce_pfs"))
                    && candidate.path().filename().u8string() != u8"sce_pfs")
                    throw std::runtime_error("PFS: savedata sce_pfs directory has unsupported casing");
                continue;
            }
            if (is_savedata_system_file(relative, "sealedkey")
                || (is_savedata_system_file(relative, "param.sfo") && (!source_layer || !source_layer->find(relative))))
                continue;

            const bool directory = fs::is_directory(status);
            if (!directory && !fs::is_regular_file(status))
                throw std::runtime_error("PFS: refusing to migrate a non-regular savedata entry");
            const auto *existing = source_layer ? source_layer->find(relative) : nullptr;
            if (existing && directory != static_cast<bool>(existing->attributes & 0x8000))
                throw std::runtime_error("PFS: savedata entry type conflicts with its PFS record");
            if (!existing)
                has_untracked_entries = true;
            if (!seen_paths.insert(savedata_import_key(relative)).second)
                throw std::runtime_error("PFS: case-insensitive savedata path collision during migration");

            entries.push_back({ relative, directory, existing != nullptr });
            if (directory)
                self(self, relative);
        }
    };
    collect_directory(collect_directory, {});
}

static void verify_savedata_import_entries(const Layer &source_layer, const std::set<std::string> &seen_paths) {
    const auto verify_directory = [&](auto &&self, const fs::path &relative_parent) -> void {
        for (const auto &entry : source_layer.children(relative_parent)) {
            const auto relative = relative_parent / fs::u8path(entry.name);
            if (is_savedata_system_file(relative, "sealedkey"))
                continue;
            if (!seen_paths.contains(savedata_import_key(relative)))
                throw std::runtime_error("PFS: tracked savedata entry is missing during migration");
            if (entry.attributes & 0x8000)
                self(self, relative);
        }
    };
    verify_directory(verify_directory, {});
}
} // namespace

void recover_savedata_migration(const std::filesystem::path &root) {
    namespace fs = std::filesystem;
    if (root.empty() || root.filename().empty())
        throw std::runtime_error("PFS: invalid savedata migration recovery path");
    std::error_code error;
    const auto root_status = fs::symlink_status(root, error);
    if (!error && fs::exists(root_status))
        return;
    if (error && error != std::errc::no_such_file_or_directory)
        throw fs::filesystem_error("PFS: cannot inspect savedata migration target", root, error);

    const auto parent = root.parent_path();
    if (!fs::is_directory(fs::symlink_status(parent)))
        return;
    const auto prefix = savedata_migration_backup_prefix(root);
    std::vector<fs::path> backups;
    for (const auto &candidate : fs::directory_iterator(parent)) {
        const auto filename = candidate.path().filename().string();
        if (!filename.starts_with(prefix))
            continue;
        const auto status = fs::symlink_status(candidate.path());
        if (is_reparse_point(candidate.path(), status) || !fs::is_directory(status))
            throw std::runtime_error("PFS: invalid savedata migration backup");
        backups.push_back(candidate.path());
    }
    if (backups.empty())
        return;
    if (backups.size() != 1)
        throw std::runtime_error("PFS: multiple savedata migration backups require manual recovery");
    detail::publish_directory(backups.front(), root);
    LOG_WARN("Recovered savedata '{}' from an interrupted PFS migration", root.filename().string());
}

bool migrate_savedata(const std::filesystem::path &root, const std::string &title_id,
    const std::function<SavedataIdentity()> &identity_provider) {
    namespace fs = std::filesystem;
    if (root.empty() || root.filename().empty())
        throw std::runtime_error("PFS: invalid legacy savedata directory");
    const auto parent = root.parent_path();
    const auto root_status = fs::symlink_status(root);
    if (!fs::is_directory(root_status) || is_reparse_point(root, root_status))
        throw std::runtime_error("PFS: invalid legacy savedata directory");

    std::unique_ptr<Layer> source_layer;
    const auto pfs_path = root / "sce_pfs";
    std::error_code error;
    const auto pfs_status = fs::symlink_status(pfs_path, error);
    if (error && error != std::errc::no_such_file_or_directory)
        throw fs::filesystem_error("PFS: cannot inspect savedata PFS directory", pfs_path, error);
    if (!error && fs::exists(pfs_status)) {
        if (is_reparse_point(pfs_path, pfs_status) || !fs::is_directory(pfs_status))
            throw std::runtime_error("PFS: invalid savedata PFS directory");
        if (!fs::is_empty(pfs_path))
            source_layer = std::make_unique<Layer>(root);
    }

    std::vector<SavedataImportEntry> entries;
    std::set<std::string> seen_paths;
    bool has_untracked_entries = false;
    collect_savedata_import_entries(root, source_layer.get(), entries, seen_paths, has_untracked_entries);
    if (source_layer)
        verify_savedata_import_entries(*source_layer, seen_paths);
    if (source_layer && !has_untracked_entries)
        return false;

    const auto stage = parent / random_stage_name(".vita3k-migrate-");
    if (!fs::create_directory(stage))
        throw std::runtime_error("PFS: savedata migration staging directory already exists");
    const auto staged_root = stage / root.filename();
    const auto backup = parent / random_stage_name(savedata_migration_backup_prefix(root).c_str());
    bool original_moved = false;
    try {
        const auto directory_name = root.filename().u8string();
        const auto identity = identity_provider();
        const SavedataMetadata metadata{ std::string(directory_name.begin(), directory_name.end()), title_id, identity.open_psid, identity.account_id };
        create_savedata(staged_root, metadata);
        {
            PfsSession session(staged_root);
            for (const auto &entry : entries) {
                if (entry.directory)
                    session.create_directories(entry.relative_path);
            }
            for (const auto &entry : entries) {
                if (entry.directory)
                    continue;
                std::vector<uint8_t> contents;
                if (entry.tracked) {
                    const auto existing = source_layer->read(entry.relative_path);
                    if (!existing)
                        throw std::runtime_error("PFS: cannot read tracked savedata file during migration");
                    contents = *existing;
                } else {
                    contents = detail::read_file(root / entry.relative_path, detail::max_file_size);
                }
                session.write(entry.relative_path, 0, contents, true, false, contents.size());
                const auto verified = session.read(entry.relative_path);
                if (!verified || *verified != contents)
                    throw std::runtime_error("PFS: cannot verify imported savedata file");
            }
        }
        {
            const Layer verified(staged_root);
            for (const auto &entry : entries) {
                const auto *record = verified.find(entry.relative_path);
                if (!record || entry.directory != static_cast<bool>(record->attributes & 0x8000)
                    || (!entry.directory && !verified.read(entry.relative_path)))
                    throw std::runtime_error("PFS: migrated savedata verification failed");
            }
        }

        detail::publish_directory(root, backup);
        original_moved = true;
        try {
            detail::publish_directory(staged_root, root);
        } catch (...) {
            std::error_code target_error;
            const auto target_status = fs::symlink_status(root, target_error);
            const bool target_exists = !target_error && fs::exists(target_status);
            if (!target_exists) {
                detail::publish_directory(backup, root);
                original_moved = false;
            }
            throw;
        }
        original_moved = false;

        std::error_code cleanup_error;
        fs::remove_all(backup, cleanup_error);
        if (cleanup_error)
            LOG_WARN("PFS: migrated savedata backup remains at '{}': {}", backup, cleanup_error.message());
        cleanup_error.clear();
        fs::remove_all(stage, cleanup_error);
        if (cleanup_error)
            LOG_WARN("PFS: savedata migration staging directory remains at '{}': {}", stage, cleanup_error.message());
    } catch (...) {
        if (!original_moved) {
            std::error_code cleanup_error;
            fs::remove_all(stage, cleanup_error);
            if (cleanup_error)
                LOG_WARN("PFS: savedata migration staging directory remains at '{}': {}", stage, cleanup_error.message());
        }
        throw;
    }
    return true;
}

static std::string appmeta_migration_backup_prefix(const fs::path &root) {
    const auto name = root.filename().u8string();
    uint32_t hash = 2166136261u;
    for (const char8_t character : name) {
        hash ^= static_cast<uint8_t>(character);
        hash *= 16777619u;
    }
    std::ostringstream prefix;
    prefix << ".vita3k-appmeta-ubackup-" << std::hex << std::setw(8) << std::setfill('0') << hash << '-';
    return prefix.str();
}

void recover_appmeta_migration(const fs::path &root) {
    if (root.empty() || root.filename().empty())
        throw std::runtime_error("PFS: invalid appmeta migration recovery path");
    std::error_code error;
    const auto root_status = fs::symlink_status(root, error);
    if (!error && fs::exists(root_status))
        return;
    if (error && error != std::errc::no_such_file_or_directory)
        throw fs::filesystem_error("PFS: cannot inspect appmeta migration target", root, error);

    const auto parent = root.parent_path();
    const auto parent_status = fs::symlink_status(parent, error);
    if (error || !fs::is_directory(parent_status) || is_reparse_point(parent, parent_status))
        return;
    const auto prefix = appmeta_migration_backup_prefix(root);
    std::vector<fs::path> backups;
    for (const auto &candidate : fs::directory_iterator(parent)) {
        if (!candidate.path().filename().string().starts_with(prefix))
            continue;
        const auto status = fs::symlink_status(candidate.path());
        if (is_reparse_point(candidate.path(), status) || !fs::is_directory(status))
            throw std::runtime_error("PFS: invalid appmeta migration backup");
        backups.push_back(candidate.path());
    }
    if (backups.empty())
        return;
    if (backups.size() != 1)
        throw std::runtime_error("PFS: multiple appmeta migration backups require manual recovery");
    detail::publish_directory(backups.front(), root);
    LOG_WARN("Recovered appmeta '{}' from an interrupted PFS migration", root.filename().string());
}

bool migrate_appmeta(const fs::path &root) {
    if (root.empty() || root.filename().empty())
        throw std::runtime_error("PFS: invalid appmeta migration directory");
    recover_appmeta_migration(root);

    std::error_code error;
    const auto root_status = fs::symlink_status(root, error);
    if (error == std::errc::no_such_file_or_directory || (!error && !fs::exists(root_status))) {
        create_initial_appmeta(root);
        return true;
    }
    if (error)
        throw fs::filesystem_error("PFS: cannot inspect appmeta migration directory", root, error);
    if (!fs::is_directory(root_status) || is_reparse_point(root, root_status))
        throw std::runtime_error("PFS: invalid appmeta migration directory");

    const auto pfs_path = root / "sce_pfs";
    const auto pfs_status = fs::symlink_status(pfs_path, error);
    if (error && error != std::errc::no_such_file_or_directory)
        throw fs::filesystem_error("PFS: cannot inspect appmeta migration layer", pfs_path, error);
    if (!error && fs::exists(pfs_status)) {
        if (is_reparse_point(pfs_path, pfs_status) || !fs::is_directory(pfs_status))
            throw std::runtime_error("PFS: invalid appmeta migration layer");
        return false;
    }

    std::vector<SavedataImportEntry> entries;
    std::set<std::string> seen_paths;
    bool has_untracked_entries = false;
    collect_savedata_import_entries(root, nullptr, entries, seen_paths, has_untracked_entries);
    static_cast<void>(has_untracked_entries);

    const auto parent = root.parent_path();
    const auto stage = parent / random_stage_name(".vita3k-appmeta-migrate-");
    if (!fs::create_directory(stage))
        throw std::runtime_error("PFS: appmeta migration staging directory already exists");
    const auto staged_root = stage / root.filename();
    const auto backup = parent / random_stage_name(appmeta_migration_backup_prefix(root).c_str());
    bool original_moved = false;
    try {
        create_initial_appmeta(staged_root);
        {
            PfsSession session(staged_root);
            for (const auto &entry : entries) {
                if (entry.directory)
                    session.create_directories(entry.relative_path);
            }
            for (const auto &entry : entries) {
                if (entry.directory)
                    continue;
                const auto contents = detail::read_file(root / entry.relative_path, detail::max_file_size);
                session.write(entry.relative_path, 0, contents, true, false, contents.size());
                const auto verified = session.read(entry.relative_path);
                if (!verified || *verified != contents)
                    throw std::runtime_error("PFS: cannot verify imported appmeta file");
            }
        }
        {
            const Layer verified(staged_root);
            for (const auto &entry : entries) {
                const auto *record = verified.find(entry.relative_path);
                if (!record || entry.directory != static_cast<bool>(record->attributes & 0x8000)
                    || (!entry.directory && !verified.read(entry.relative_path)))
                    throw std::runtime_error("PFS: migrated appmeta verification failed");
            }
        }

        detail::publish_directory(root, backup);
        original_moved = true;
        try {
            detail::publish_directory(staged_root, root);
        } catch (...) {
            std::error_code target_error;
            const auto target_status = fs::symlink_status(root, target_error);
            if (target_error || !fs::exists(target_status)) {
                detail::publish_directory(backup, root);
                original_moved = false;
            }
            throw;
        }
        original_moved = false;

        std::error_code cleanup_error;
        fs::remove_all(backup, cleanup_error);
        if (cleanup_error)
            LOG_WARN("PFS: migrated appmeta backup remains at '{}': {}", backup, cleanup_error.message());
        cleanup_error.clear();
        fs::remove_all(stage, cleanup_error);
        if (cleanup_error)
            LOG_WARN("PFS: appmeta migration staging directory remains at '{}': {}", stage, cleanup_error.message());
    } catch (...) {
        if (!original_moved) {
            std::error_code cleanup_error;
            fs::remove_all(stage, cleanup_error);
            if (cleanup_error)
                LOG_WARN("PFS: appmeta migration staging directory remains at '{}': {}", stage, cleanup_error.message());
        }
        throw;
    }
    return true;
}

} // namespace pfsmgr

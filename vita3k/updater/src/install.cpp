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

#include <updater/functions.h>

#include <util/fs.h>
#include <util/log.h>

#include <fmt/format.h>
#include <miniz.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace {

namespace stdfs = std::filesystem;

constexpr std::string_view k_backup_suffix = ".vita3k-old";
constexpr std::string_view k_staging_dir_name = ".vita3k-update";
constexpr std::string_view k_pending_marker_name = ".vita3k-update-pending";
constexpr std::string_view k_lock_name = ".vita3k-update.lock";

// Held for a whole install or cleanup, so two Vita3K processes never touch the staging directory,
// the backups or the marker of the same install directory at the same time
class InstallDirectoryLock {
public:
    explicit InstallDirectoryLock(const std::filesystem::path &install_dir) {
        const std::filesystem::path path = install_dir / k_lock_name;
#ifdef _WIN32
        // No sharing makes a second open fail while this one is held, and the file goes away with the handle
        m_handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
#else
        // The file is never deleted, otherwise two processes could each lock a different file under the same name
        m_fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (m_fd >= 0 && flock(m_fd, LOCK_EX | LOCK_NB) != 0) {
            close(m_fd);
            m_fd = -1;
        }
#endif
    }

    ~InstallDirectoryLock() {
#ifdef _WIN32
        if (m_handle != INVALID_HANDLE_VALUE)
            CloseHandle(m_handle);
#else
        if (m_fd >= 0)
            close(m_fd);
#endif
    }

    InstallDirectoryLock(const InstallDirectoryLock &) = delete;
    InstallDirectoryLock &operator=(const InstallDirectoryLock &) = delete;

    bool locked() const {
#ifdef _WIN32
        return m_handle != INVALID_HANDLE_VALUE;
#else
        return m_fd >= 0;
#endif
    }

private:
#ifdef _WIN32
    HANDLE m_handle = INVALID_HANDLE_VALUE;
#else
    int m_fd = -1;
#endif
};

// One replacement that already happened, kept so a failure halfway through can be undone.
struct AppliedFile {
    stdfs::path destination;
    // Both empty when the update added a file that did not exist before.
    stdfs::path backup;
    // The backup relative to the install directory, as written to the pending marker.
    std::string record;
};

stdfs::path backup_path_for(const stdfs::path &destination) {
    stdfs::path backup = destination;
    backup += k_backup_suffix;
    return backup;
}

struct FileCloser {
    void operator()(std::FILE *file) const { std::fclose(file); }
};
using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

// Fails when the path already exists, so a file or symlink left there is never opened or truncated
UniqueFile create_new_file(const stdfs::path &path) {
#ifdef _WIN32
    return UniqueFile(_wfopen(path.c_str(), L"wbx"));
#else
    return UniqueFile(std::fopen(path.c_str(), "wbx"));
#endif
}

// Picks an unused name starting with `base`, so concurrent Vita3K processes never share a temporary file
UniqueFile create_unique_file(const stdfs::path &base, stdfs::path &created) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 16; ++attempt) {
        stdfs::path candidate = base;
        candidate += fmt::format("-{:x}-{}", stamp, attempt);
        UniqueFile file = create_new_file(candidate);
        if (file) {
            created = std::move(candidate);
            return file;
        }
        if (errno != EEXIST)
            return {};
    }
    return {};
}

bool close_file(UniqueFile &file) {
    return std::fclose(file.release()) == 0;
}

bool write_to_file(std::FILE *file, std::span<const uint8_t> data) {
    return std::fwrite(data.data(), 1, data.size(), file) == data.size();
}

// Writes next to the target and renames over it, so the old content stays intact until the new one is complete
bool replace_file(const stdfs::path &target, std::string_view content) {
    stdfs::path base = target;
    base += ".tmp";

    stdfs::path temporary;
    UniqueFile file = create_unique_file(base, temporary);
    if (!file)
        return false;

    std::error_code ec;
    const bool written = write_to_file(file.get(), std::span(reinterpret_cast<const uint8_t *>(content.data()), content.size()));
    if (!close_file(file) || !written) {
        stdfs::remove(temporary, ec);
        return false;
    }

    stdfs::rename(temporary, target, ec);
    if (ec) {
        stdfs::remove(temporary, ec);
        return false;
    }
    return true;
}

constexpr stdfs::perms k_exec_bits = stdfs::perms::owner_exec | stdfs::perms::group_exec | stdfs::perms::others_exec;

// The archive may not carry Unix permissions, and a Vita3K binary that lost its exec bit would not start again
bool carry_over_exec_bits(const stdfs::perms previous, const stdfs::path &destination, std::error_code &ec) {
    ec.clear();
    const stdfs::perms wanted = previous & k_exec_bits;
    if (wanted == stdfs::perms::none)
        return true;

    stdfs::permissions(destination, wanted, stdfs::perm_options::add, ec);
    return !ec;
}

// Returns false if the archive is corrupt or holds an entry that would be written outside of `out_dir`
bool extract_zip(std::span<const uint8_t> data, const stdfs::path &out_dir) {
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, data.data(), data.size(), 0)) {
        LOG_ERROR("Failed to open the update archive");
        return false;
    }

    bool success = true;
    const mz_uint file_count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < file_count && success; ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat)) {
            success = false;
            break;
        }
        if (stat.m_is_directory)
            continue;

        const std::string name(stat.m_filename);
        const stdfs::path relative = fs_utils::utf8_to_path(name);
        if (relative.empty() || relative.has_root_path()
            || std::any_of(relative.begin(), relative.end(), [](const stdfs::path &part) { return part == ".."; })) {
            LOG_ERROR("Refusing to extract {} outside of the staging directory", name);
            success = false;
            break;
        }

        const stdfs::path destination = out_dir / relative;
        std::error_code ec;
        stdfs::create_directories(destination.parent_path(), ec);

        UniqueFile out = create_new_file(destination);
        const auto write = [](void *opaque, mz_uint64, const void *buffer, size_t size) -> size_t {
            return std::fwrite(buffer, 1, size, static_cast<std::FILE *>(opaque));
        };
        const bool extracted = out && mz_zip_reader_extract_to_callback(&zip, i, write, out.get(), 0);
        if (!out || !close_file(out) || !extracted) {
            LOG_ERROR("Failed to extract {} from the update archive", name);
            success = false;
            break;
        }

        // The Unix mode is kept in the upper 16 bits of the external attributes, only for archives made on Unix
        constexpr mz_uint16 k_zip_host_unix = 3;
        if ((stat.m_version_made_by >> 8) == k_zip_host_unix && ((stat.m_external_attr >> 16) & 0111)) {
            stdfs::permissions(destination, k_exec_bits, stdfs::perm_options::add, ec);
            if (ec) {
                LOG_ERROR("Could not make {} executable: {}", name, ec.message());
                success = false;
                break;
            }
        }
    }

    mz_zip_reader_end(&zip);
    return success;
}

bool install_appimage(std::span<const uint8_t> payload, const stdfs::path &appimage, std::string &error_message) {
    stdfs::path base = appimage;
    base += ".vita3k-new";

    std::error_code ec;
    stdfs::path staged;
    {
        UniqueFile out = create_unique_file(base, staged);
        if (!out) {
            error_message = fmt::format("Could not create the new AppImage next to {}", fs_utils::path_to_utf8(appimage));
            return false;
        }

        const bool written = write_to_file(out.get(), payload);
        if (!close_file(out) || !written) {
            stdfs::remove(staged, ec);
            error_message = fmt::format("Could not write the new AppImage to {}", fs_utils::path_to_utf8(staged));
            return false;
        }
    }

    // An AppImage that is not executable cannot be launched again
    constexpr stdfs::perms appimage_perms = stdfs::perms::owner_all | stdfs::perms::group_read | stdfs::perms::group_exec | stdfs::perms::others_read | stdfs::perms::others_exec;
    stdfs::permissions(staged, appimage_perms, ec);
    if (ec) {
        error_message = fmt::format("Could not make {} executable: {}", fs_utils::path_to_utf8(staged), ec.message());
        stdfs::remove(staged, ec);
        return false;
    }

    // Renaming over the old AppImage is atomic, and the running one keeps the inode it was mounted from
    stdfs::rename(staged, appimage, ec);
    if (ec) {
        error_message = fmt::format("Could not replace {}: {}", fs_utils::path_to_utf8(appimage), ec.message());
        stdfs::remove(staged, ec);
        return false;
    }

    LOG_INFO("Replaced the AppImage at {}", fs_utils::path_to_utf8(appimage));
    return true;
}

bool is_directory_writable(const stdfs::path &directory) {
    std::error_code ec;
    if (!stdfs::is_directory(directory, ec))
        return false;

    stdfs::path probe;
    UniqueFile file = create_unique_file(directory / ".vita3k-write-test", probe);
    if (!file)
        return false;

    file.reset();
    stdfs::remove(probe, ec);
    return true;
}

// An incomplete list would install some files of the new version next to the old ones, so any error is fatal
bool collect_staged_files(const stdfs::path &staging, std::vector<stdfs::path> &files) {
    std::error_code ec;
    stdfs::recursive_directory_iterator it(staging, ec);
    if (ec)
        return false;

    for (const stdfs::recursive_directory_iterator end; it != end;) {
        if (it->is_regular_file(ec)) {
            stdfs::path relative = stdfs::relative(it->path(), staging, ec);
            if (ec || relative.empty())
                return false;

            files.push_back(std::move(relative));
        } else if (ec) {
            return false;
        }

        it.increment(ec);
        if (ec)
            return false;
    }

    return true;
}

// True when a directory between install_dir and the file is a symlink, a junction or not a directory,
// which would make writes or deletions land outside install_dir. Missing directories are fine.
bool has_unsafe_parent(const stdfs::path &install_dir, const stdfs::path &relative) {
    stdfs::path current = install_dir;
    for (const stdfs::path &part : relative.parent_path()) {
        current /= part;

        std::error_code ec;
        const stdfs::file_status status = stdfs::symlink_status(current, ec);
        if (status.type() == stdfs::file_type::not_found)
            return false;
        if (ec || status.type() != stdfs::file_type::directory)
            return true;
    }
    return false;
}

// Adds the marker record of every backup that could not be put back to `unrestored`
void undo_applied_files(const std::vector<AppliedFile> &applied, std::vector<std::string> &unrestored) {
    for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
        // Renaming the backup replaces the new file, so it does not have to be removed first
        std::error_code ec;
        if (it->backup.empty())
            stdfs::remove(it->destination, ec);
        else
            stdfs::rename(it->backup, it->destination, ec);
        if (!ec)
            continue;

        LOG_ERROR("Could not roll back {}: {}", fs_utils::path_to_utf8(it->destination), ec.message());
        if (!it->backup.empty())
            unrestored.push_back(it->record);
    }
}

// A missing marker reads as no records. False when the marker exists but could not be read completely,
// in which case it must be kept as it is.
bool read_backup_records(const stdfs::path &marker, std::vector<std::string> &records) {
    records.clear();

    std::error_code ec;
    if (!stdfs::exists(marker, ec))
        return !ec;

    std::ifstream in(marker, std::ios::binary);
    if (!in)
        return false;

    for (std::string line; std::getline(in, line);) {
        if (!line.empty())
            records.push_back(std::move(line));
    }
    return !in.bad();
}

bool write_backup_records(const stdfs::path &marker, const std::vector<std::string> &records) {
    if (records.empty()) {
        std::error_code ec;
        stdfs::remove(marker, ec);
        return !ec;
    }

    std::string content;
    for (const std::string &record : records)
        content += record + '\n';
    return replace_file(marker, content);
}

} // namespace

namespace updater {

std::string appimage_path() {
#if defined(__linux__) && !defined(__ANDROID__)
    const char *path = std::getenv("APPIMAGE");
    if (path && *path)
        return path;
#endif
    return {};
}

std::string release_asset_name() {
#if defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    return "windows-arm64-latest.zip";
#else
    return "windows-latest.zip";
#endif
#elif defined(__linux__) && !defined(__ANDROID__)
#if defined(__aarch64__)
    return appimage_path().empty() ? "ubuntu-aarch64-latest.zip" : "Vita3K-aarch64.AppImage";
#else
    return appimage_path().empty() ? "ubuntu-latest.zip" : "Vita3K-x86_64.AppImage";
#endif
#else
    return {};
#endif
}

std::string release_asset_url() {
    const std::string asset = release_asset_name();
    if (asset.empty())
        return {};

    return fmt::format("https://github.com/Vita3K/Vita3K/releases/download/continuous/{}", asset);
}

bool can_self_update(const stdfs::path &binary_dir, const stdfs::path &static_assets_dir) {
    if (release_asset_name().empty())
        return false;

    // The mounted AppImage is read-only, but the file itself is replaced by a rename in its folder
    const std::string appimage = appimage_path();
    if (!appimage.empty())
        return is_directory_writable(stdfs::path(appimage).parent_path());

    // install_update only writes below binary_dir, so static assets loaded from elsewhere (a system-wide install) would stay old
    std::error_code ec;
    if (!static_assets_dir.empty() && !stdfs::equivalent(binary_dir, static_assets_dir, ec))
        return false;

    // The permission bits do not reflect ACLs or read-only mounts, so try to create a file instead
    return is_directory_writable(binary_dir);
}

bool install_update(std::span<const uint8_t> archive_data, const stdfs::path &install_dir, std::string &error_message) {
    const std::string appimage = appimage_path();
    if (!appimage.empty())
        return install_appimage(archive_data, appimage, error_message);

    const InstallDirectoryLock lock(install_dir);
    if (!lock.locked()) {
        error_message = fmt::format("Another Vita3K process is updating {}, or the folder cannot be written.", fs_utils::path_to_utf8(install_dir));
        return false;
    }

    const stdfs::path staging = install_dir / k_staging_dir_name;

    // Files left from an earlier attempt would otherwise be installed along with this update
    std::error_code ec;
    stdfs::remove_all(staging, ec);
    if (!ec)
        stdfs::create_directories(staging, ec);
    if (ec) {
        error_message = fmt::format("Could not prepare the update staging directory {}: {}", fs_utils::path_to_utf8(staging), ec.message());
        return false;
    }

    const stdfs::path marker = install_dir / k_pending_marker_name;
    std::vector<AppliedFile> applied;
    std::vector<std::string> unrestored;
    std::vector<stdfs::path> created_directories;
    const auto fail = [&](std::string message) {
        undo_applied_files(applied, unrestored);

        // Deepest first, and remove() leaves any directory that still holds something
        std::ranges::sort(created_directories, std::ranges::greater{}, [](const stdfs::path &dir) { return dir.native().size(); });
        for (const stdfs::path &dir : created_directories) {
            std::error_code remove_error;
            stdfs::remove(dir, remove_error);
        }

        // A backup that could not be put back is the only copy of the previous file now, and an older marker
        // entry with the same name would make the next launch delete it
        if (!unrestored.empty()) {
            std::vector<std::string> records;
            bool updated = read_backup_records(marker, records);
            if (updated) {
                std::erase_if(records, [&](const std::string &record) { return std::ranges::find(unrestored, record) != unrestored.end(); });
                updated = write_backup_records(marker, records);
            }
            if (!updated)
                LOG_ERROR("Could not update {}, move the *{} files away before starting Vita3K again", fs_utils::path_to_utf8(marker), k_backup_suffix);
        }

        std::error_code cleanup_error;
        stdfs::remove_all(staging, cleanup_error);
        error_message = std::move(message);
        return false;
    };

    if (!extract_zip(archive_data, staging))
        return fail("The downloaded update archive could not be extracted.");

    std::vector<stdfs::path> staged_files;
    if (!collect_staged_files(staging, staged_files))
        return fail("The extracted update files could not be listed.");
    if (staged_files.empty())
        return fail("The downloaded update archive did not contain any file.");

    // Unreadable means no backup is known to be safe to replace
    std::vector<std::string> pending_records;
    if (!read_backup_records(marker, pending_records))
        pending_records.clear();

    applied.reserve(staged_files.size());

    for (const stdfs::path &relative : staged_files) {
        const stdfs::path source = staging / relative;
        const stdfs::path destination = install_dir / relative;

        if (has_unsafe_parent(install_dir, relative))
            return fail(fmt::format("{} is inside a symlinked or unexpected folder, the update only writes inside {}.", fs_utils::path_to_utf8(destination), fs_utils::path_to_utf8(install_dir)));

        for (stdfs::path dir = destination.parent_path(); dir != install_dir && dir != dir.parent_path(); dir = dir.parent_path()) {
            if (stdfs::exists(dir, ec))
                break;
            created_directories.push_back(dir);
        }
        stdfs::create_directories(destination.parent_path(), ec);

        AppliedFile entry{ destination, {}, {} };
        stdfs::perms previous_perms = stdfs::perms::none;
        // symlink_status also sees a dangling symlink, which the rename below would replace without a backup
        const stdfs::file_status entry_status = stdfs::symlink_status(destination, ec);
        const bool destination_exists = entry_status.type() != stdfs::file_type::not_found;
        if (ec && destination_exists)
            return fail(fmt::format("Could not check {}: {}", fs_utils::path_to_utf8(destination), ec.message()));
        // A folder cannot be swapped for a file and back reliably, and the next launch could not delete its backup
        if (entry_status.type() == stdfs::file_type::directory)
            return fail(fmt::format("{} is a folder, but the update has a file with that name.", fs_utils::path_to_utf8(destination)));
        if (destination_exists) {
            const stdfs::file_status target_status = stdfs::status(destination, ec);
            if (!ec)
                previous_perms = target_status.permissions();

            const stdfs::path backup = backup_path_for(destination);
            const std::string record = fs_utils::path_to_utf8(backup_path_for(relative));
            const stdfs::file_status backup_status = stdfs::symlink_status(backup, ec);
            if (backup_status.type() != stdfs::file_type::not_found) {
                if (ec)
                    return fail(fmt::format("Could not check {}: {}", fs_utils::path_to_utf8(backup), ec.message()));
                // Only a backup the marker lists is left from an update that went through. Any other one may be
                // the only copy of a file that a failed rollback could not put back.
                if (std::ranges::find(pending_records, record) == pending_records.end())
                    return fail(fmt::format("{} already exists and may be the only copy of an older file, move it away and try again.", fs_utils::path_to_utf8(backup)));

                stdfs::remove(backup, ec);
                if (ec)
                    return fail(fmt::format("Could not remove the old backup {}: {}", fs_utils::path_to_utf8(backup), ec.message()));
            }

            // Windows locks the running executable and its DLLs against writes, but still allows renaming them
            stdfs::rename(destination, backup, ec);
            if (ec)
                return fail(fmt::format("Could not move {} out of the way: {}", fs_utils::path_to_utf8(destination), ec.message()));

            entry.backup = backup;
            entry.record = record;
        }

        stdfs::rename(source, destination, ec);
        if (ec) {
            const std::string message = fmt::format("Could not install {}: {}", fs_utils::path_to_utf8(destination), ec.message());
            if (!entry.backup.empty()) {
                std::error_code restore_error;
                stdfs::rename(entry.backup, destination, restore_error);
                if (restore_error) {
                    LOG_ERROR("Could not roll back {}: {}", fs_utils::path_to_utf8(destination), restore_error.message());
                    unrestored.push_back(entry.record);
                }
            }
            return fail(message);
        }

        // Registered first, so the rollback also puts back the file that was just replaced
        applied.push_back(std::move(entry));
        if (!carry_over_exec_bits(previous_perms, destination, ec))
            return fail(fmt::format("Could not make {} executable: {}", fs_utils::path_to_utf8(destination), ec.message()));
    }

    stdfs::remove_all(staging, ec);

    // The next launch deletes exactly these files instead of searching the install directory, which may hold user data.
    // Entries a previous update could not delete yet are kept.
    std::vector<std::string> records;
    bool recorded = read_backup_records(marker, records);
    if (recorded) {
        for (const AppliedFile &file : applied) {
            if (!file.record.empty())
                records.push_back(file.record);
        }
        recorded = write_backup_records(marker, records);
    }

    // The update is already in place, so a failure here only leaves the old files behind
    if (!recorded)
        LOG_WARN("Could not record the update backups in {}, the *{} files can be deleted by hand", fs_utils::path_to_utf8(marker), k_backup_suffix);

    LOG_INFO("Installed {} updated file(s) in {}", applied.size(), fs_utils::path_to_utf8(install_dir));
    return true;
}

void remove_update_backups(const stdfs::path &install_dir) {
    const stdfs::path marker = install_dir / k_pending_marker_name;

    std::error_code ec;
    if (!stdfs::exists(marker, ec))
        return;

    // Another process may be in the middle of an update, the next launch retries
    const InstallDirectoryLock lock(install_dir);
    if (!lock.locked())
        return;

    std::vector<std::string> records;
    if (!read_backup_records(marker, records)) {
        LOG_WARN("Could not read {}, the update backups are kept", fs_utils::path_to_utf8(marker));
        return;
    }

    stdfs::remove_all(install_dir / k_staging_dir_name, ec);

    std::vector<std::string> remaining;
    for (std::string &record : records) {
        const stdfs::path relative = fs_utils::utf8_to_path(record);
        if (relative.empty() || relative.has_root_path() || relative.extension() != stdfs::path(k_backup_suffix)
            || std::any_of(relative.begin(), relative.end(), [](const stdfs::path &part) { return part == ".."; }))
            continue;

        // The folder may have been replaced by a symlink since the update, never delete through it
        if (has_unsafe_parent(install_dir, relative)) {
            LOG_WARN("Not removing the update backup {}, it is inside a symlinked or unexpected folder", record);
            continue;
        }

        stdfs::remove(install_dir / relative, ec);
        if (ec) {
            // The previous process may still be exiting and holding its files, so retry on the next launch
            LOG_WARN("Could not remove the leftover update backup {}", record);
            remaining.push_back(std::move(record));
        }
    }

    if (!write_backup_records(marker, remaining))
        LOG_WARN("Could not rewrite {}", fs_utils::path_to_utf8(marker));
}

} // namespace updater

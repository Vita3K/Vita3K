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

#pragma once

#undef st_atime
#undef st_ctime
#undef st_mtime

#include <io/VitaIoDevice.h>
#include <io/state.h>
#include <io/types.h>
#include <pfsmgr/functions.h>

#include <mem/util.h>
#include <util/fs.h>

#include <functional>
#include <limits>
#include <span>
#include <string>

struct IOState;
struct KernelState;
struct MemState;
template <typename T>
class Ptr;

inline SceUID invalid_fd = -1;

void init_device_paths(IOState &io, const fs::path &vita_fs_path);
void configure_process_io_access(IOState &io, KernelState &kernel, MemState &mem, uint64_t auth_id);
// Configures savedata0 from io's current application and savedata identity, then mounts or creates it.
bool init_savedata_app_path(IOState &io, const fs::path &vita_fs_path, const std::function<pfsmgr::SavedataIdentity()> &identity_provider);
// Requires savedata0 to be configured and any protected savedata to be mounted.
// Returns 0, EBADFD for an unavailable/unconfigured mount, EIO for invalid or
// inaccessible data/publication, EEXIST on a creation race, or ENOMEM. Errors
// are negative SCE_ERROR_ERRNO_* values; existing slot files are never modified.
int initialize_savedata_slots(IOState &io, const fs::path &vita_fs_path);
int create_protected_savedata_directories(IOState &io, const fs::path &relative_path);
int write_protected_savedata(IOState &io, const fs::path &relative_path, uint64_t offset,
    std::span<const uint8_t> data, std::optional<uint64_t> truncate_size = std::nullopt);
int remove_protected_savedata(IOState &io, const fs::path &relative_path);
bool init(IOState &io, const fs::path &cache_path, const fs::path &log_path, const fs::path &vita_fs_path, bool redirect_stdio);
void io_deinit(IOState &io);
// open_error is zero after a successful open, even if a later read fails.
bool read_file_to_buffer(IOState &io, const char *path, const fs::path &vita_fs_path, std::vector<uint8_t> &buffer, const char *export_name,
    size_t max_size = std::numeric_limits<size_t>::max(), int *open_error = nullptr, bool quiet_missing_mount = false);

bool find_case_isens_path(IOState &io, const VitaIoDevice &device, const fs::path &translated_path, const fs::path &system_path);
fs::path find_in_cache(IOState &io, const std::string &system_path);

fs::path expand_path(IOState &io, const char *path, const fs::path &vita_fs_path);
std::string translate_path(const char *path, VitaIoDevice &device, const IOState::DevicePaths &device_paths);

/**
 * @brief Copy all files from a source path to the corresponding path in the emulated PS Vita filesystem
 * and delete the source path
 *
 * @param src_path Path from the host filesystem
 * @param vita_fs_path Vita emulated filesystem
 * @param app_title_id App title ID (`PCSXXXXXX`)
 * @param app_category Content type ID as specified by `param.sfo` file
 * @return true Success
 * @return false Error
 */
bool copy_path(const fs::path &src_path, const fs::path &vita_fs_path, const std::string &app_title_id, const std::string &app_category);

SceUID open_file(IOState &io, const char *path, int flags, SceMode mode, const fs::path &vita_fs_path, const char *export_name, bool quiet_missing_mount = false, const char *display_path_override = nullptr);
SceUID open_file_guest(IOState &io, MemState &mem, Ptr<const char> path, int flags, SceMode mode, const fs::path &vita_fs_path, const char *export_name);
int open_file_async(IOState &io, KernelState &kernel, MemState &mem, SceUID thread_id, Ptr<const char> path, int flags, SceMode mode, Ptr<uint8_t> result, const fs::path &vita_fs_path, const char *export_name);
int read_file(void *data, IOState &io, SceUID fd, SceSize size, const char *export_name);
int read_file_guest(IOState &io, MemState &mem, SceUID fd, Ptr<uint8_t> data, SceSize size, const char *export_name);
int read_file_async(IOState &io, KernelState &kernel, MemState &mem, SceUID thread_id, SceUID fd, Ptr<uint8_t> data, SceSize size, Ptr<uint8_t> result, const char *export_name);
int write_file_async(IOState &io, KernelState &kernel, MemState &mem, SceUID thread_id, SceUID fd, Ptr<const uint8_t> data, SceSize size, Ptr<uint8_t> result, const char *export_name);
int complete_async_io(IOState &io, SceUID request_id, const char *export_name);
int write_file(SceUID fd, const void *data, SceSize size, IOState &io, const char *export_name);
int write_file_guest(IOState &io, MemState &mem, SceUID fd, Ptr<const uint8_t> data, SceSize size, const char *export_name);
int sync_file(IOState &io, SceUID fd, int flag, const char *export_name);
int sync_device_guest(IOState &io, MemState &mem, Ptr<const char> device, int flag, const char *export_name);
int pread_file_guest(IOState &io, MemState &mem, SceUID fd, Ptr<uint8_t> data, SceSize size, SceOff offset, const char *export_name);
int pwrite_file_guest(IOState &io, MemState &mem, SceUID fd, Ptr<const uint8_t> data, SceSize size, SceOff offset, const char *export_name);
int truncate_file(SceUID fd, unsigned long long length, IOState &io, const char *export_name);
SceOff seek_file(SceUID fd, SceOff offset, SceIoSeekMode whence, IOState &io, const char *export_name);
SceOff tell_file(IOState &io, const SceUID fd, const char *export_name);
// Read or write at an offset, the file position doesn't move
SceSSize pread_file(IOState &io, SceUID fd, void *data, SceSize size, SceOff offset, const char *export_name);
SceSSize pwrite_file(IOState &io, SceUID fd, const void *data, SceSize size, SceOff offset, const char *export_name);
// Reads and writes of a guest buffer with one io call each
int read_guest_buffer(IOState &io, const MemState &mem, SceUID fd, Address buf, SceSize size, const char *export_name);
int write_guest_buffer(IOState &io, const MemState &mem, SceUID fd, Address buf, SceSize size, const char *export_name);
SceSSize pread_guest_buffer(IOState &io, const MemState &mem, SceUID fd, Address buf, SceSize size, SceOff offset, const char *export_name);
SceSSize pwrite_guest_buffer(IOState &io, const MemState &mem, SceUID fd, Address buf, SceSize size, SceOff offset, const char *export_name);
// Answers the buffer cache commands of a file and refuses the rest
// The descriptor and command checks an ioctl makes before it reads its input and output
int ioctl_check(IOState &io, SceUID fd, int cmd, const char *export_name);
int ioctl_file(IOState &io, SceUID fd, int cmd, const void *in, void *out, SceSize out_size, const char *export_name);
// The ioctl and devctl of both the user exports and their syscalls, with guest input and output buffers
int ioctl_guest(IOState &io, const MemState &mem, SceUID fd, int cmd, Address indata, SceSize inlen, Address outdata, SceSize outlen, const char *export_name);
int devctl_guest(const MemState &mem, const fs::path &vita_fs_path, Address dev, SceInt cmd, Address indata, SceSize inlen, Address outdata, SceSize outlen, const char *export_name);
int stat_file(IOState &io, const char *file, SceIoStat *statp, const fs::path &vita_fs_path, const char *export_name, SceUID fd = invalid_fd);
int stat_file_by_fd(IOState &io, const SceUID fd, SceIoStat *statp, const fs::path &vita_fs_path, const char *export_name);
// Changes the fields of an entry that the SCE_CST bits name
int change_stat(IOState &io, const char *path, const SceIoStat *stat, int bits, const fs::path &vita_fs_path, const char *export_name);
int change_stat_by_fd(IOState &io, SceUID fd, const SceIoStat *stat, int bits, const char *export_name);
// Flushes a file opened to write, a directory has nothing to flush
int sync_file(IOState &io, SceUID fd, const char *export_name);
// Flushes the files open on the entry a path names, or every file open on the device for its root
int sync_path(IOState &io, const char *path, const fs::path &vita_fs_path, const char *export_name);
int change_stat_guest(IOState &io, MemState &mem, Ptr<const char> path, Ptr<const SceIoStat> stat, int bits, const fs::path &vita_fs_path, const char *export_name);
int change_stat_by_fd_guest(IOState &io, MemState &mem, SceUID fd, Ptr<const SceIoStat> stat, int bits, const char *export_name);
int stat_file_guest(IOState &io, MemState &mem, Ptr<const char> path, Ptr<SceIoStat> statp, const fs::path &vita_fs_path, const char *export_name);
int stat_file_by_fd_guest(IOState &io, MemState &mem, SceUID fd, Ptr<SceIoStat> statp, const fs::path &vita_fs_path, const char *export_name);
int close_file(IOState &io, SceUID fd, const char *export_name);
int remove_file(IOState &io, const char *file, const fs::path &vita_fs_path, const char *export_name);
int rename(IOState &io, const char *old_name, const char *new_name, const fs::path &vita_fs_path, const char *export_name);
int remove_file_guest(IOState &io, MemState &mem, Ptr<const char> path, const fs::path &vita_fs_path, const char *export_name);
int rename_guest(IOState &io, MemState &mem, Ptr<const char> old_path, Ptr<const char> new_path, const fs::path &vita_fs_path, const char *export_name);

int prepare_dir_path(IOState &io, const char *path, std::string &clean_path, const char *export_name);
// The caller must hold io.savedata_mutex while resolving and opening the candidates.
SceUID open_resolved_dir_locked(IOState &io, const char *path, const std::vector<std::string> &candidates, const fs::path &vita_fs_path, const char *export_name);
SceUID open_dir(IOState &io, const char *path, const fs::path &vita_fs_path, const char *export_name);
SceUID read_dir(IOState &io, SceUID fd, SceIoDirent *dent, const fs::path &vita_fs_path, const char *export_name);
int create_dir(IOState &io, const char *dir, int mode, const fs::path &vita_fs_path, const char *export_name, const bool recursive = false);
int close_dir(IOState &io, SceUID fd, const char *export_name);
int remove_dir(IOState &io, const char *dir, const fs::path &vita_fs_path, const char *export_name, const bool recursive = false);
SceUID open_dir_guest(IOState &io, MemState &mem, Ptr<const char> path, const fs::path &vita_fs_path, const char *export_name);
SceUID read_dir_guest(IOState &io, MemState &mem, SceUID fd, Ptr<SceIoDirent> dent, const fs::path &vita_fs_path, const char *export_name);
int create_dir_guest(IOState &io, MemState &mem, Ptr<const char> path, int mode, const fs::path &vita_fs_path, const char *export_name);
int remove_dir_guest(IOState &io, MemState &mem, Ptr<const char> path, const fs::path &vita_fs_path, const char *export_name);

// SceFios functions
SceUID create_overlay(IOState &io, SceFiosProcessOverlay *fios_overlay);
// Locked variants require the matching overlay mutex to already be held.
SceUID create_overlay_locked(IOState &io, SceFiosProcessOverlay *fios_overlay);
SceUID create_global_overlay_locked(FiosOverlayStore &store, SceFiosProcessOverlay *fios_overlay);
std::vector<std::string> resolve_overlay_paths(IOState &io, const char *input, const fs::path &vita_fs_path, bool for_write = false, SceUInt32 min_order = 0, SceUInt32 max_order = 0xFF, bool for_directory = false);
std::vector<std::string> resolve_overlay_paths(IOState &io, const char *input, const fs::path &vita_fs_path, bool for_write, SceUInt32 min_order, SceUInt32 max_order, bool for_directory, bool apply_overlays);
std::string resolve_path(IOState &io, const char *input, const fs::path &vita_fs_path, bool for_write = false, SceUInt32 min_order = 0, SceUInt32 max_order = 0xFF);
std::string resolve_path(IOState &io, const char *input, const fs::path &vita_fs_path, bool for_write, SceUInt32 min_order, SceUInt32 max_order, bool apply_overlays);
int resolve_overlay_path_guest(IOState &io, MemState &mem, Ptr<const char> input, Ptr<char> output, SceUInt32 output_size, int mode, SceUInt32 min_order, SceUInt32 max_order, const fs::path &vita_fs_path, const char *export_name);
int resolve_overlay_path_guest(IOState &io, MemState &mem, Ptr<const char> input, Ptr<char> output, SceUInt32 output_size, int mode, SceUInt32 min_order, SceUInt32 max_order, const fs::path &vita_fs_path, const char *export_name, bool apply_overlays);

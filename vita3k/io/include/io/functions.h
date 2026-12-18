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

#include <mem/util.h>
#include <util/fs.h>

#include <string>

struct MemState;

struct IOState;

inline SceUID invalid_fd = -1;

void init_device_paths(IOState &io);
bool init_savedata_app_path(IOState &io, const fs::path &vita_fs_path);
bool init(IOState &io, const fs::path &cache_path, const fs::path &log_path, const fs::path &vita_fs_path, bool redirect_stdio);
void io_deinit(IOState &io);

bool find_case_isens_path(IOState &io, VitaIoDevice &device, const fs::path &translated_path, const fs::path &system_path);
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

SceUID open_file(IOState &io, const char *path, int flags, SceMode mode, const fs::path &vita_fs_path, const char *export_name);
int read_file(void *data, IOState &io, SceUID fd, SceSize size, const char *export_name);
int write_file(SceUID fd, const void *data, SceSize size, const IOState &io, const char *export_name);
int truncate_file(SceUID fd, unsigned long long length, const IOState &io, const char *export_name);
SceOff seek_file(SceUID fd, SceOff offset, SceIoSeekMode whence, IOState &io, const char *export_name);
SceOff tell_file(IOState &io, const SceUID fd, const char *export_name);
// Read or write at an offset, the file position doesn't move
SceSSize pread_file(IOState &io, SceUID fd, void *data, SceSize size, SceOff offset, const char *export_name);
SceSSize pwrite_file(IOState &io, SceUID fd, const void *data, SceSize size, SceOff offset, const char *export_name);
// Reads and writes of a guest buffer with one io call each
int read_guest_buffer(IOState &io, const MemState &mem, SceUID fd, Address buf, SceSize size, const char *export_name);
int write_guest_buffer(const IOState &io, const MemState &mem, SceUID fd, Address buf, SceSize size, const char *export_name);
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
int close_file(IOState &io, SceUID fd, const char *export_name);

// The io priorities a game sees, from 0, the highest, to 4. Files and directories have one, and a
// new one takes the default of the thread that opens it. A set of another value is refused with EINVAL.
int get_priority(IOState &io, SceUID fd, const char *export_name);
int set_priority(IOState &io, SceUID fd, int priority, const char *export_name);
// Gives a new descriptor the priority it opens with, a tty one has none
void set_open_priority(IOState &io, SceUID fd, int priority);
int get_process_default_priority(IOState &io);
int get_default_priority(IOState &io, SceUID thread_id);
int set_process_default_priority(IOState &io, int priority, const char *export_name);
int set_thread_default_priority(IOState &io, SceUID thread_id, int priority, const char *export_name);

int remove_file(IOState &io, const char *file, const fs::path &vita_fs_path, const char *export_name);
int rename(IOState &io, const char *old_name, const char *new_name, const fs::path &vita_fs_path, const char *export_name);

SceUID open_dir(IOState &io, const char *path, const fs::path &vita_fs_path, const char *export_name);
SceUID read_dir(IOState &io, SceUID fd, SceIoDirent *dent, const fs::path &vita_fs_path, const char *export_name);
int create_dir(IOState &io, const char *dir, int mode, const fs::path &vita_fs_path, const char *export_name, const bool recursive = false);
int close_dir(IOState &io, SceUID fd, const char *export_name);
int remove_dir(IOState &io, const char *dir, const fs::path &vita_fs_path, const char *export_name, const bool recursive = false);

// SceFios functions
SceUID create_overlay(IOState &io, SceFiosProcessOverlay *fios_overlay);
std::string resolve_path(IOState &io, const char *input, const SceUInt32 min_order = 0, const SceUInt32 max_order = 0x7F);

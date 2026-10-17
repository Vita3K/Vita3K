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

#include <np/trophy/context.h>

#include <atomic>
#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <string>
#include <vector>

struct EmuEnvState;
struct SfoFile;

struct SaveEntry {
    std::string rel_path;
    time_t last_updated;
};

struct SaveDataInfo {
    time_t last_updated = 0;
    time_t last_uploaded = 0;
    uint64_t total_size = 0;
    std::vector<SaveEntry> files;
};

struct TrophyGroupProgress {
    uint32_t total_count = 0;
    uint32_t unlocked_count = 0;
    uint32_t progress = 0;
    std::vector<std::string> unlocked_ids;
};

struct TrophySync {
    time_t last_updated;
    std::vector<std::string> unlocked_ids;
    uint32_t platinum = 0;
    uint32_t gold = 0;
    uint32_t silver = 0;
    uint32_t bronze = 0;
    uint32_t progress = 0;
};

struct TrophyProgressInfo {
    std::map<std::string, uint32_t> progress = {};
    std::map<std::string, std::vector<std::string>> unlocked_ids = {};
    std::map<std::string, std::map<np::trophy::SceNpTrophyGrade, uint32_t>> unlocked_type_count = {};
    std::map<int32_t, TrophyGroupProgress> groups;
    uint32_t total_count = 0;
    time_t last_updated;
};

enum SaveDataType {
    SAVE_DATA_TYPE_CLOUD = 0,
    SAVE_DATA_TYPE_LOCAL = 1,
};

enum OnlineStorageState {
    ONLINE_STORAGE_SELECT,
    ONLINE_STORAGE_UPLOAD,
    ONLINE_STORAGE_DOWNLOAD,
    ONLINE_STORAGE_CLOSE_APP_WARNING,
    ONLINE_STORAGE_WAIT_APP_CLOSE,
    ONLINE_STORAGE_COPYING,
};

bool load_and_compute_trophy_stats(EmuEnvState &emuenv, np::trophy::Context &context, const std::string &np_com_id,
    TrophyProgressInfo &trophy_progress_info, std::string *scan_error = nullptr,
    bool *legacy_progress_migrated = nullptr, bool *progress_missing = nullptr);

namespace v3kn {

struct Error;
using TrophySyncErrorCallback = std::function<void(const Error &)>;

bool get_savedata_info(EmuEnvState &emuenv, const std::string &titleid, Error &error);
void download_savedata(EmuEnvState &emuenv, const std::string &titleid, std::function<void(const Error &)> on_error);
void upload_savedata(EmuEnvState &emuenv, const std::string &titleid, std::function<void(const Error &)> on_error);
void start_trophy_sync(EmuEnvState &emuenv, std::map<std::string, TrophySync> trophy_progress,
    std::atomic<float> &sync_progress, std::atomic<bool> &sync_cancel,
    std::vector<std::string> &sync_downloaded, TrophySyncErrorCallback on_error = {});
void start_trophy_auto_sync(EmuEnvState &emuenv, TrophySyncErrorCallback on_error = {});
void add_pending_trophy_sync(EmuEnvState &emuenv, const std::string &np_com_id);
void sync_game_stitle(EmuEnvState &emuenv, std::string title_id, const SfoFile &sfo);

} // namespace v3kn

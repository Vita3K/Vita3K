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

#include "private.h"

#include <gui-imgui/functions.h>

#include <util/fs.h>
#include <util/log.h>
#include <util/safe_time.h>
#include <util/string_utils.h>

#include <config/state.h>
#include <dialog/state.h>
#include <io/state.h>
#include <np/trophy/collection.h>
#include <np/trophy/context.h>
#include <rtc/rtc.h>
#include <v3kn/account.h>
#include <v3kn/storage.h>

#include <stb_image.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

namespace gui {
using namespace np::trophy;

struct NPComId {
    std::map<std::string, std::string> name;
    std::map<std::string, std::string> name_single_line;
    std::map<std::string, std::string> detail;
    std::vector<std::string> group_id;
    std::map<std::string, uint32_t> trophy_count_by_group;
    std::map<std::string, std::vector<std::string>> trophy_id_by_group;
    tm updated;
    std::map<std::string, uint32_t> unlocked_count;
    std::map<std::string, uint32_t> progress;
    std::map<std::string, std::map<std::string, std::string>> unlocked_type_count;

    TrophyProgressInfo trophy_progress_info;
    CollectionSnapshot collection;
};

static std::string make_single_line_title(std::string title) {
    std::erase_if(title, [](const char character) { return character == '\r' || character == '\n'; });
    return title;
}

struct NPComIdSort {
    std::string id;
    std::string name;
    uint32_t progress;
    time_t updated;
};

static std::map<std::string, NPComId> np_com_id_info;
static std::vector<NPComIdSort> np_com_id_list;
static std::atomic<float> sync_progress{ 0.f };
static std::atomic<bool> sync_cancel{ false };
static std::vector<std::string> sync_downloaded;
static std::mutex sync_error_mutex;
static std::string sync_error;
static bool sync_refresh_pending = false;
static std::chrono::steady_clock::time_point sync_start_time;

enum class TrophyDialogState {
    NONE,
    SYNC_TROPHY,
    DELETE_ALL,
    DELETE_ZERO_PROGRESS,
};
static TrophyDialogState trophy_dialog_state = TrophyDialogState::NONE;
static std::vector<std::string> zero_progress_delete_ids;

static bool valid_trophy_comm_id(const std::string &id) {
    return id.size() == 12 && id[9] == '_'
        && std::all_of(id.begin(), id.begin() + 9, [](unsigned char character) { return std::isalnum(character); })
        && std::isdigit(static_cast<unsigned char>(id[10]))
        && std::isdigit(static_cast<unsigned char>(id[11]));
}

static bool has_unlocked_trophies(const NPComId &info) {
    const auto unlocked_ids = info.trophy_progress_info.unlocked_ids.find("global");
    return unlocked_ids != info.trophy_progress_info.unlocked_ids.end() && !unlocked_ids->second.empty();
}

static std::vector<std::string> zero_progress_trophy_ids() {
    std::vector<std::string> ids;
    for (const auto &[id, info] : np_com_id_info) {
        if (!has_unlocked_trophies(info))
            ids.push_back(id);
    }
    return ids;
}

static bool remove_trophy_title_files(const std::string &np_com_id,
    const fs::path &trophy_path, const fs::path &legacy_trophy_path) {
    std::error_code remove_error;
    fs::remove_all(trophy_path / "conf" / np_com_id, remove_error);
    if (!remove_error)
        fs::remove_all(trophy_path / "data" / np_com_id, remove_error);
    if (!remove_error)
        fs::remove_all(legacy_trophy_path / "conf" / np_com_id, remove_error);
    if (!remove_error)
        fs::remove_all(legacy_trophy_path / "data" / np_com_id, remove_error);
    if (remove_error) {
        LOG_ERROR("Failed to remove trophy data for {}: {}", np_com_id, remove_error.message());
        return false;
    }
    return true;
}

static bool remove_trophy_title_data(const std::string &np_com_id, Context &context,
    const fs::path &trophy_path, const fs::path &legacy_trophy_path) {
    if (!context.remove_trophy_user_index_entry()) {
        LOG_ERROR("Failed to remove trophy index entry for {}", np_com_id);
        return false;
    }
    return remove_trophy_title_files(np_com_id, trophy_path, legacy_trophy_path);
}

static TrophySync make_trophy_sync(const TrophyProgressInfo &progress) {
    TrophySync result{};
    result.last_updated = progress.last_updated;
    if (const auto it = progress.progress.find("global"); it != progress.progress.end())
        result.progress = it->second;
    if (const auto it = progress.unlocked_ids.find("global"); it != progress.unlocked_ids.end())
        result.unlocked_ids = it->second;
    if (const auto it = progress.unlocked_type_count.find("global"); it != progress.unlocked_type_count.end()) {
        const auto &counts = it->second;
        const auto count = [&counts](SceNpTrophyGrade grade) {
            const auto found = counts.find(grade);
            return found == counts.end() ? 0u : found->second;
        };
        result.platinum = count(SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM);
        result.gold = count(SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD);
        result.silver = count(SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER);
        result.bronze = count(SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE);
    }
    return result;
}

static void start_collection_trophy_sync(EmuEnvState &emuenv) {
    {
        std::lock_guard lock(sync_error_mutex);
        sync_error.clear();
    }
    sync_progress = 0.f;
    sync_cancel = false;
    sync_downloaded.clear();
    sync_refresh_pending = false;
    trophy_dialog_state = TrophyDialogState::SYNC_TROPHY;
    sync_start_time = std::chrono::steady_clock::now();
    std::map<std::string, TrophySync> trophy_progress;
    for (const auto &[id, info] : np_com_id_info) {
        const auto unlocked = info.trophy_progress_info.unlocked_ids.find("global");
        if (unlocked != info.trophy_progress_info.unlocked_ids.end() && !unlocked->second.empty())
            trophy_progress.emplace(id, make_trophy_sync(info.trophy_progress_info));
    }
    v3kn::start_trophy_sync(emuenv, std::move(trophy_progress), sync_progress, sync_cancel, sync_downloaded,
        [](const v3kn::Error &error) {
            std::lock_guard lock(sync_error_mutex);
            sync_error = error.message.empty() && error.response
                ? error.response->body
                : error.message;
            if (sync_error.empty())
                sync_error = "Trophy synchronization failed.";
        });
}

enum class NpComIdSortType {
    UPDATED,
    NAME,
    PROGRESS
};
static NpComIdSortType np_com_id_sort;
static bool show_hidden_trophy = false;

enum class TrophyCollectionMigrationState {
    IDLE,
    RUNNING,
    READY,
};
static std::atomic<TrophyCollectionMigrationState> trophy_collection_migration_state{ TrophyCollectionMigrationState::IDLE };
static bool trophy_collection_data_loaded = false;

static CollectionSource make_collection_source(const EmuEnvState &emuenv) {
    CollectionSource source;
    source.io = const_cast<IOState *>(&emuenv.io);
    source.vita_fs_path = emuenv.vita_fs_path;
    source.user_id = emuenv.io.user_id;
    source.lang = static_cast<uint32_t>(emuenv.cfg.sys_lang);
    return source;
}

static bool load_collection_icon(GuiState &gui, const std::string &np_com_id,
    const std::string &group_id, const std::string &icon_path) {
    if (icon_path.empty())
        return false;

    std::ifstream icon_file(fs_utils::utf8_to_path(icon_path), std::ios::binary);
    if (!icon_file) {
        LOG_WARN("Could not open Trophy icon {} for {}", icon_path, np_com_id);
        return false;
    }
    std::vector<uint8_t> buffer((std::istreambuf_iterator<char>(icon_file)), std::istreambuf_iterator<char>());
    if (buffer.empty()) {
        LOG_WARN("Trophy icon {} is empty for {}", icon_path, np_com_id);
        return false;
    }

    int32_t width = 0;
    int32_t height = 0;
    stbi_uc *data = stbi_load_from_memory(buffer.data(), static_cast<int>(buffer.size()),
        &width, &height, nullptr, STBI_rgb_alpha);
    if (!data) {
        LOG_ERROR("Invalid Trophy icon {} for {}", icon_path, np_com_id);
        return false;
    }

    gui.trophy_np_com_id_list_icons[np_com_id][group_id] = ImGui_Texture(gui.imgui_state.get(), data, width, height);
    stbi_image_free(data);
    return true;
}

static void set_grade_summary(NPComId &info, const std::string &group_id, const std::array<int, 5> &counts) {
    const auto platinum = counts[static_cast<size_t>(SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM)];
    const auto gold = counts[static_cast<size_t>(SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD)];
    const auto silver = counts[static_cast<size_t>(SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER)];
    const auto bronze = counts[static_cast<size_t>(SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE)];
    info.unlocked_type_count[group_id]["detail"] = fmt::format("P:{}  G:{}  S:{}  B:{}", platinum, gold, silver, bronze);
    info.unlocked_type_count[group_id]["general"] = fmt::format("{}   {}   {}   {}", platinum, gold, silver, bronze);
}

static void populate_collection_info(GuiState &gui, const std::string &np_com_id, NPComId &info, bool load_icons) {
    const auto &collection = info.collection;
    info.group_id.clear();
    info.name.clear();
    info.name_single_line.clear();
    info.detail.clear();
    info.trophy_count_by_group.clear();
    info.trophy_id_by_group.clear();
    info.unlocked_count.clear();
    info.progress.clear();
    info.unlocked_type_count.clear();

    info.name["global"] = collection.title;
    info.name_single_line["global"] = make_single_line_title(collection.title);
    info.detail["global"] = collection.detail;
    if (load_icons)
        load_collection_icon(gui, np_com_id, "global", collection.icon_path);
    for (const auto &group : collection.groups) {
        info.group_id.push_back(group.id);
        info.name[group.id] = group.name;
        info.name_single_line[group.id] = make_single_line_title(group.name);
        info.detail[group.id] = group.detail;
        info.trophy_count_by_group[group.id] = static_cast<uint32_t>(group.total);
        info.unlocked_count[group.id] = static_cast<uint32_t>(group.unlocked);
        info.progress[group.id] = group.progress;
        set_grade_summary(info, group.id, group.grade_unlocked);
        if (load_icons && group.id != "-1")
            load_collection_icon(gui, np_com_id, group.id, group.icon_path);
    }

    for (const auto &trophy : collection.trophies)
        info.trophy_id_by_group[trophy.group_id].push_back(fmt::format("{:03}", trophy.id));

    info.trophy_count_by_group["global"] = static_cast<uint32_t>(collection.total);
    info.unlocked_count["global"] = static_cast<uint32_t>(collection.unlocked);
    info.progress["global"] = collection.progress;
    set_grade_summary(info, "global", collection.grade_unlocked);
}

struct Trophy {
    std::string name;
    std::string detail;
    std::map<std::string, std::string> type;
    std::string hidden;
    tm unlocked_time{};
    bool has_unlocked_time = false;
    bool earned = false;
};

struct TrophySort {
    std::string id;
    time_t earned;
    SceNpTrophyGrade grade;
    std::string name;
};

static std::map<std::string, Trophy> trophy_info;
static std::vector<TrophySort> trophy_list;

enum class TrophySortType {
    ORIGINAL,
    EARNED,
    GRADE,
    NAME,
};
static TrophySortType trophy_sort;

static bool trophy_ticks_to_local_time(uint64_t ticks, tm &local_time) {
    if (ticks < RTC_OFFSET)
        return false;

    const auto unix_seconds = (ticks - RTC_OFFSET) / VITA_CLOCKS_PER_SEC;
    if (unix_seconds > static_cast<uint64_t>(std::numeric_limits<time_t>::max()))
        return false;

    const auto timestamp = static_cast<time_t>(unix_seconds);
    tm converted{};
#ifdef _WIN32
    if (SAFE_LOCALTIME(&timestamp, &converted) != 0)
        return false;
#else
    if (SAFE_LOCALTIME(&timestamp, &converted) == nullptr)
        return false;
#endif
    local_time = converted;
    return true;
}

static void get_trophy_list(GuiState &gui, const std::string &np_com_id, const std::string &group_id) {
    gui.trophy_list.clear();
    trophy_info.clear();
    trophy_list.clear();

    const auto &collection = np_com_id_info[np_com_id].collection;
    for (const auto &record : collection.trophies) {
        if (record.group_id != group_id || record.id < 0 || record.id >= static_cast<int>(MAX_TROPHIES))
            continue;

        const auto trophy_id = fmt::format("{:03}", record.id);
        auto &info = trophy_info[trophy_id];
        info.name = record.name;
        info.detail = record.detail;
        info.hidden = record.hidden ? "yes" : "no";
        info.earned = record.earned;

        auto &common = gui.lang.common.main;
        const auto grade = static_cast<SceNpTrophyGrade>(record.grade);
        switch (grade) {
        case SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM:
            info.type["general"] = "P";
            info.type["detail"] = common["platinum"];
            break;
        case SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD:
            info.type["general"] = "G";
            info.type["detail"] = common["gold"];
            break;
        case SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER:
            info.type["general"] = "S";
            info.type["detail"] = common["silver"];
            break;
        case SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE:
            info.type["general"] = "B";
            info.type["detail"] = common["bronze"];
            break;
        default:
            LOG_ERROR("Trophy id {} has unknown grade {}", trophy_id, record.grade);
            break;
        }

        int32_t width = 0;
        int32_t height = 0;
        std::ifstream icon_file(fs_utils::utf8_to_path(record.icon_path), std::ios::binary);
        if (!icon_file) {
            LOG_WARN("Could not open Trophy icon {} for {}", record.icon_path, np_com_id);
        } else {
            std::vector<uint8_t> buffer((std::istreambuf_iterator<char>(icon_file)), std::istreambuf_iterator<char>());
            stbi_uc *data = buffer.empty() ? nullptr
                                           : stbi_load_from_memory(buffer.data(), static_cast<int>(buffer.size()),
                                                 &width, &height, nullptr, STBI_rgb_alpha);
            if (!data) {
                LOG_WARN("Could not decode Trophy icon {} for {}", record.icon_path, np_com_id);
            } else {
                gui.trophy_list[trophy_id] = ImGui_Texture(gui.imgui_state.get(), data, width, height);
                stbi_image_free(data);
            }
        }

        info.has_unlocked_time = info.earned && trophy_ticks_to_local_time(record.timestamp, info.unlocked_time);
        const auto unlocked = info.has_unlocked_time
            ? static_cast<time_t>((record.timestamp - RTC_OFFSET) / VITA_CLOCKS_PER_SEC)
            : time_t{ 0 };
        if (info.earned && !info.has_unlocked_time)
            LOG_WARN("Invalid Trophy unlock timestamp for {} trophy {}", np_com_id, trophy_id);
        trophy_list.push_back({ trophy_id, unlocked, grade, info.name });
    }
    trophy_sort = TrophySortType::ORIGINAL;
}

enum class ScrollType {
    Undefined,
    NPCom,
    Trophy,
    Group
};
static ScrollType scroll_type = ScrollType::Undefined;
static std::string np_com_id_selected, group_id_selected, trophy_id_selected, delete_np_com_id;
static bool detail_np_com_id = false;
static bool set_scroll_pos = false;
static ImGuiTextFilter search_bar;
static std::map<ScrollType, float> scroll_pos;

void open_trophy_unlocked(GuiState &gui, EmuEnvState &, const std::string &np_com_id, const std::string &trophy_id) {
    np_com_id_selected = np_com_id;
    for (const auto &[group_id, trophy_ids] : np_com_id_info[np_com_id].trophy_id_by_group) {
        if (std::find(trophy_ids.begin(), trophy_ids.end(), trophy_id) != trophy_ids.end()) {
            group_id_selected = group_id;
            break;
        }
    }
    trophy_id_selected = trophy_id;
    get_trophy_list(gui, np_com_id_selected, group_id_selected);
}

static std::vector<std::string> list_legacy_trophy_data_ids(const CollectionSource &source) {
    std::vector<std::string> ids;
    const auto data_root = source.vita_fs_path / "ux0" / "user" / source.user_id / "trophy" / "data";
    std::error_code scan_error;
    if (!fs::is_directory(data_root, scan_error)) {
        if (scan_error && scan_error != std::errc::no_such_file_or_directory
            && scan_error != std::errc::not_a_directory) {
            LOG_WARN("Could not inspect legacy Trophy data directory {}: {}",
                fs_utils::path_to_utf8(data_root), scan_error.message());
        }
        return ids;
    }

    fs::directory_iterator entry(data_root, scan_error), end;
    for (; entry != end && !scan_error; entry.increment(scan_error)) {
        std::error_code entry_error;
        if (!entry->is_directory(entry_error)) {
            if (entry_error)
                LOG_WARN("Could not inspect legacy Trophy directory {}: {}",
                    fs_utils::path_to_utf8(entry->path()), entry_error.message());
            continue;
        }

        const auto id = entry->path().filename().string();
        if (valid_trophy_comm_id(id))
            ids.push_back(id);
    }
    if (scan_error)
        LOG_WARN("Could not scan legacy Trophy data directory {}: {}",
            fs_utils::path_to_utf8(data_root), scan_error.message());
    return ids;
}

static void migrate_trophy_collection_data(const CollectionSource &source,
    const std::function<void(size_t, size_t)> &progress = {}) {
    const auto legacy_ids = list_legacy_trophy_data_ids(source);
    auto collection_ids = list_collection_ids(source);
    for (const auto &np_com_id : list_collection_progress_ids(source)) {
        if (std::find(collection_ids.begin(), collection_ids.end(), np_com_id) == collection_ids.end())
            collection_ids.push_back(np_com_id);
    }
    for (const auto &np_com_id : legacy_ids) {
        if (std::find(collection_ids.begin(), collection_ids.end(), np_com_id) == collection_ids.end())
            collection_ids.push_back(np_com_id);
    }

    if (progress)
        progress(0, legacy_ids.size());

    size_t completed = 0;
    for (const auto &np_com_id : collection_ids) {
        if (!valid_trophy_comm_id(np_com_id))
            continue;

        Context context;
        std::string error_message;
        if (load_collection_progress_context(source, np_com_id, context, nullptr, nullptr, &error_message)
            == CollectionProgressStatus::Error) {
            LOG_WARN("Failed to migrate Trophy progress for {} before loading the collection: {}",
                np_com_id, error_message);
        }
        if (std::find(legacy_ids.begin(), legacy_ids.end(), np_com_id) != legacy_ids.end()) {
            ++completed;
            if (progress)
                progress(completed, legacy_ids.size());
        }
    }
}

void migrate_user_trophy_data(EmuEnvState &emuenv, const std::function<void(size_t, size_t)> &progress) {
    migrate_trophy_collection_data(make_collection_source(emuenv), progress);
}

static void load_trophy_collection_data(GuiState &gui, EmuEnvState &emuenv) {
    gui.trophy_np_com_id_list_icons.clear();
    gui.trophy_list.clear();
    np_com_id_info.clear();
    np_com_id_list.clear();

    const auto source = make_collection_source(emuenv);
    const auto collection_ids = list_collection_ids(source, false);
    for (const auto &np_com_id : list_collection_progress_ids(source)) {
        if (std::find(collection_ids.begin(), collection_ids.end(), np_com_id) != collection_ids.end())
            continue;
        auto info_it = np_com_id_info.try_emplace(np_com_id).first;
        auto &info = info_it->second;
        Context progress_context;
        bool progress_missing = false;
        if (!load_and_compute_trophy_stats(emuenv, progress_context, np_com_id,
                info.trophy_progress_info, nullptr, nullptr, &progress_missing)) {
            LOG_WARN("Failed to load Trophy progress for NP communication ID {}", np_com_id);
            np_com_id_info.erase(info_it);
        } else if (progress_missing) {
            np_com_id_info.erase(info_it);
        }
    }

    for (const auto &np_com_id : collection_ids) {
        if (!valid_trophy_comm_id(np_com_id))
            continue;

        auto info_it = np_com_id_info.try_emplace(np_com_id).first;
        auto &info = info_it->second;
        Context progress_context;
        bool progress_missing = false;
        if (!load_and_compute_trophy_stats(emuenv, progress_context, np_com_id,
                info.trophy_progress_info, nullptr, nullptr, &progress_missing)) {
            LOG_WARN("Failed to load Trophy progress for NP communication ID {}", np_com_id);
            np_com_id_info.erase(info_it);
            continue;
        }
        if (!load_collection(source, np_com_id, info.collection,
                progress_missing ? nullptr : &progress_context)) {
            np_com_id_info.erase(info_it);
            continue;
        }

        SAFE_LOCALTIME(&info.trophy_progress_info.last_updated, &info.updated);
        populate_collection_info(gui, np_com_id, info, true);
        np_com_id_list.push_back({ np_com_id, info.name_single_line["global"],
            info.progress["global"], info.trophy_progress_info.last_updated });
    }

    np_com_id_sort = NpComIdSortType::UPDATED;
    std::sort(np_com_id_list.begin(), np_com_id_list.end(), [](const auto &ta, const auto &tb) {
        return ta.updated > tb.updated;
    });
}

static void draw_trophy_restoration_overlay(GuiState &gui) {
    const auto &viewport = sdl::get_viewport();
    const ImVec2 viewport_size(viewport.logical_width, viewport.logical_height);
    const ImVec2 viewport_pos(viewport.logical_x, viewport.logical_y);
    const ImVec2 res_scale(viewport.scale_x, viewport.scale_y);
    const ImVec2 scale(res_scale.x * viewport.manual_dpi_scale,
        res_scale.y * viewport.manual_dpi_scale);
    const ImVec2 panel_size(756.f * scale.x, 436.f * scale.y);
    const ImVec2 panel_pos(viewport_pos.x + (viewport_size.x - panel_size.x) / 2.f,
        viewport_pos.y + (viewport_size.y - panel_size.y) / 2.f);

    ImGui::SetNextWindowPos(viewport_pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(viewport_size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
    ImGui::SetNextWindowBgAlpha(0.40f);
    ImGui::Begin("##trophy_restoration_overlay", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove
            | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoInputs);

    ImGui::SetCursorScreenPos(panel_pos);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 15.f * scale.x);
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(54, 56, 60, 255));
    ImGui::BeginChild("##trophy_restoration_panel", panel_size, ImGuiChildFlags_Borders,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::SetWindowFontScale(1.5f * res_scale.x);
    const auto &text = gui.lang.trophy_collection.at("restoring_trophy_info");
    const auto text_size = ImGui::CalcTextSize(text.c_str());
    ImGui::SetCursorPos(ImVec2((panel_size.x - text_size.x) / 2.f, (panel_size.y - text_size.y) / 2.f));
    ImGui::TextColored(GUI_COLOR_TEXT, "%s", text.c_str());
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    ImGui::End();
    ImGui::PopStyleVar(3);
}

void update_trophy_collection(GuiState &gui, EmuEnvState &emuenv) {
    if (!trophy_collection_data_loaded)
        draw_trophy_restoration_overlay(gui);

    auto expected = TrophyCollectionMigrationState::READY;
    if (!trophy_collection_migration_state.compare_exchange_strong(expected, TrophyCollectionMigrationState::IDLE))
        return;

    load_trophy_collection_data(gui, emuenv);
    trophy_collection_data_loaded = true;
}

void init_trophy_collection(GuiState &gui, EmuEnvState &emuenv) {
    auto expected = TrophyCollectionMigrationState::IDLE;
    if (!trophy_collection_migration_state.compare_exchange_strong(
            expected, TrophyCollectionMigrationState::RUNNING)) {
        return;
    }

    gui.trophy_np_com_id_list_icons.clear();
    gui.trophy_list.clear();
    np_com_id_info.clear();
    np_com_id_list.clear();
    trophy_collection_data_loaded = false;

    const auto source = make_collection_source(emuenv);
    std::thread([source]() {
        try {
            migrate_trophy_collection_data(source);
        } catch (const fs::filesystem_error &error) {
            LOG_ERROR("Trophy Collection migration failed: {}", error.what());
        }
        trophy_collection_migration_state.store(TrophyCollectionMigrationState::READY);
    }).detach();
}

static void refresh_synced_trophies(GuiState &gui, EmuEnvState &emuenv) {
    std::thread([&gui, &emuenv]() {
        const auto source = make_collection_source(emuenv);
        for (const auto &np_com_id : sync_downloaded) {
            const auto [info_it, inserted] = np_com_id_info.try_emplace(np_com_id);
            auto &info = info_it->second;
            Context progress_context;
            bool progress_missing = false;
            if (!load_and_compute_trophy_stats(emuenv, progress_context, np_com_id,
                    info.trophy_progress_info, nullptr, nullptr, &progress_missing)) {
                LOG_WARN("Failed to load trophy stats for synced trophy: {}", np_com_id);
                if (inserted)
                    np_com_id_info.erase(info_it);
                continue;
            }

            auto list_it = std::find_if(np_com_id_list.begin(), np_com_id_list.end(), [&np_com_id](const auto &entry) {
                return entry.id == np_com_id;
            });
            if (!load_collection(source, np_com_id, info.collection,
                    progress_missing ? nullptr : &progress_context)) {
                if (list_it != np_com_id_list.end()) {
                    LOG_WARN("Failed to load Trophy configuration for synced trophy {}", np_com_id);
                    if (inserted)
                        np_com_id_info.erase(info_it);
                }
                continue;
            }
            populate_collection_info(gui, np_com_id, info, list_it == np_com_id_list.end());

            SAFE_LOCALTIME(&info.trophy_progress_info.last_updated, &info.updated);
            const auto last_updated = info.trophy_progress_info.last_updated;
            const auto local_progress = info.progress["global"];
            if (list_it == np_com_id_list.end())
                np_com_id_list.push_back({ np_com_id, info.collection.title, local_progress, last_updated });
            else {
                list_it->progress = local_progress;
                list_it->updated = last_updated;
            }
        }

        std::sort(np_com_id_list.begin(), np_com_id_list.end(), [](const auto &a, const auto &b) {
            return a.updated > b.updated;
        });
        sync_downloaded.clear();
    }).detach();
}

void draw_trophy_collection(GuiState &gui, EmuEnvState &emuenv) {
    const ImVec2 VIEWPORT_POS(sdl::get_viewport().logical_x, sdl::get_viewport().logical_y);
    const ImVec2 VIEWPORT_SIZE(sdl::get_viewport().logical_width, sdl::get_viewport().logical_height);
    const ImVec2 RES_SCALE(sdl::get_viewport().scale_x, sdl::get_viewport().scale_y);
    const ImVec2 SCALE(RES_SCALE.x * sdl::get_viewport().manual_dpi_scale,
        RES_SCALE.y * sdl::get_viewport().manual_dpi_scale);

    const auto INFORMATION_BAR_HEIGHT = 32.f * SCALE.y;

    const auto SIZE_ICON_LIST = ImVec2(160.f * SCALE.x, 88.f * SCALE.y);
    const auto SIZE_TROPHY_LIST = ImVec2(80.f * SCALE.x, 80.f * SCALE.y);

    const auto BUTTON_SIZE = ImVec2(310.f * SCALE.x, 46.f * SCALE.y);

    const ImVec2 WINDOW_POS(VIEWPORT_POS.x, VIEWPORT_POS.y + INFORMATION_BAR_HEIGHT);
    const ImVec2 WINDOW_SIZE(VIEWPORT_SIZE.x, VIEWPORT_SIZE.y - INFORMATION_BAR_HEIGHT);

    const auto SIZE_LIST = ImVec2((!np_com_id_selected.empty() && group_id_selected.empty() ? 810.f : 800.f) * SCALE.x, 416.f * SCALE.y);
    const auto SIZE_INFO = ImVec2(820.f * SCALE.x, 484.f * SCALE.y);
    const auto POPUP_SIZE = ImVec2(756.0f * SCALE.x, 436.0f * SCALE.y);

    const auto TROPHY_PATH{ emuenv.vita_fs_path / "ur0/user" / emuenv.io.user_id / "trophy" };
    const auto LEGACY_TROPHY_PATH{ emuenv.vita_fs_path / "ux0/user" / emuenv.io.user_id / "trophy" };

    const auto is_background = gui.apps_background.contains("NPXS10008");
    const auto is_12_hour_format = emuenv.cfg.sys_time_format == SCE_SYSTEM_PARAM_TIME_FORMAT_12HOUR;

    ImGui::SetNextWindowPos(WINDOW_POS, ImGuiCond_Always);
    ImGui::SetNextWindowSize(WINDOW_SIZE, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
    ImGui::Begin("##trophy_collection", &gui.vita_area.trophy_collection, ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(3);

    const auto draw_list = ImGui::GetBackgroundDrawList();
    const ImVec2 BG_POS_MAX(VIEWPORT_POS.x + VIEWPORT_SIZE.x, VIEWPORT_POS.y + VIEWPORT_SIZE.y);
    if (is_background)
        draw_list->AddImage(gui.apps_background["NPXS10008"], VIEWPORT_POS, BG_POS_MAX);
    else
        draw_list->AddRectFilled(VIEWPORT_POS, BG_POS_MAX, IM_COL32(31.f, 12.f, 0.f, 255.f), 0.f, ImDrawFlags_RoundCornersAll);

    if (!trophy_collection_data_loaded) {
        ImGui::End();
        return;
    }

    auto &lang = gui.lang.trophy_collection;
    auto &common = gui.lang.common.main;
    const auto hidden_trophy_str = gui.lang.common.main["hidden_trophy"].c_str();

    if (group_id_selected.empty()) {
        ImGui::SetWindowFontScale(1.4f * RES_SCALE.x);
        if (!np_com_id_list.empty() && np_com_id_selected.empty()) {
            ImGui::SetCursorPos(ImVec2(10.f * SCALE.x, (27.f * SCALE.y) - (ImGui::CalcTextSize(common["search"].c_str()).y / 2.f)));
            ImGui::TextColored(GUI_COLOR_TEXT, "%s", common["search"].c_str());
            ImGui::SameLine();
            search_bar.Draw("##search_bar", 180 * SCALE.x);
        }
        ImGui::SetCursorPos(ImVec2(WINDOW_SIZE.x - (292.f * SCALE.x), (24.f * SCALE.y)));
        if (gui.vita_icons.contains("trophy_all")) {
            const ImVec2 original_icon_size(364.f, 132.f);
            const auto ratio = original_icon_size.x / original_icon_size.y;
            const auto icon_height = (66.f * SCALE.y);
            ImGui::Image(gui.vita_icons["trophy_all"], ImVec2(icon_height * ratio, icon_height));
        } else
            ImGui::TextColored(GUI_COLOR_TEXT, "P   G   S   B");
        ImGui::SetCursorPosY(96.f * SCALE.y);
        ImGui::Separator();
        ImGui::SetWindowFontScale(1.f);
    }
    ImGui::SetNextWindowPos(ImVec2(WINDOW_POS.x + (90.f * SCALE.x), WINDOW_POS.y + (!trophy_id_selected.empty() || detail_np_com_id ? 16.0f : 96.f) * SCALE.y), ImGuiCond_Always);
    ImGui::BeginChild("##trophy_collection_child", !trophy_id_selected.empty() || detail_np_com_id ? SIZE_INFO : SIZE_LIST, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);

    // Trophy Collection
    if (np_com_id_list.empty()) {
        ImGui::SetWindowFontScale(1.6f * RES_SCALE.x);
        ImGui::SetCursorPosY(140.f * SCALE.y);
        ImGui::TextWrapped("%s", lang["no_trophies"].c_str());
    } else {
        // Set Scroll Pos
        if (set_scroll_pos) {
            ImGui::SetScrollY(scroll_pos[scroll_type]);
            set_scroll_pos = false;
        }

        const auto get_grade_icon_str = [&](const std::string &trophy_id) {
            const auto hidden_trophy = !trophy_info[trophy_id].earned && trophy_info[trophy_id].hidden == "yes";
            std::string grade_icon_str = "trophy_";
            const auto grade = np_com_id_info[np_com_id_selected].collection.context.trophy_kinds[string_utils::stoi_def(trophy_id, 0, "trophy id")];
            if (!hidden_trophy || show_hidden_trophy) {
                switch (grade) {
                case SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE:
                    grade_icon_str += "bronze";
                    break;
                case SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER:
                    grade_icon_str += "silver";
                    break;
                case SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD:
                    grade_icon_str += "gold";
                    break;
                case SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM:
                    grade_icon_str += "platinum";
                    break;
                default:
                    grade_icon_str += "bronze";
                    break;
                }
            } else
                grade_icon_str += "hidden";

            return grade_icon_str;
        };
        const auto draw_grade_count = [&](const char *icon_name, const uint32_t count, const float spacing_after) {
            const auto row_pos = ImGui::GetCursorPos();
            const ImVec2 icon_size(32.f * SCALE.x, 32.f * SCALE.y);
            const auto text_pos_y = row_pos.y + (2.f * SCALE.y);

            if (gui.vita_icons.contains(icon_name)) {
                ImGui::SetCursorPos(row_pos);
                ImGui::Image(gui.vita_icons[icon_name], icon_size);
                ImGui::SameLine(0.f, 0.f * SCALE.x);
                ImGui::SetCursorPosY(text_pos_y);
            }

            ImGui::TextColored(GUI_COLOR_TEXT, "%u", count);
            if (spacing_after > 0.f)
                ImGui::SameLine(0.f, spacing_after);
        };
        const auto draw_unlocked_group_count_icons = [&](const auto &np_com_id, const auto &group_id) {
            auto &trophy_progress_info = np_com_id_info[np_com_id].trophy_progress_info;

            draw_grade_count("trophy_platinum", trophy_progress_info.unlocked_type_count[group_id][SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM], 10.f * SCALE.x);
            draw_grade_count("trophy_gold", trophy_progress_info.unlocked_type_count[group_id][SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD], 10.f * SCALE.x);
            draw_grade_count("trophy_silver", trophy_progress_info.unlocked_type_count[group_id][SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER], 10.f * SCALE.x);
            draw_grade_count("trophy_bronze", trophy_progress_info.unlocked_type_count[group_id][SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE], 0.f);
        };
        const bool has_all_grade_icons = gui.vita_icons.contains("trophy_platinum")
            && gui.vita_icons.contains("trophy_gold")
            && gui.vita_icons.contains("trophy_silver")
            && gui.vita_icons.contains("trophy_bronze");

        if (np_com_id_selected.empty()) {
            // Ask Delete Trophy Popup
            if (!delete_np_com_id.empty()) {
                ImGui::SetNextWindowPos(WINDOW_POS, ImGuiCond_Always);
                ImGui::SetNextWindowSize(WINDOW_SIZE, ImGuiCond_Always);
                ImGui::Begin("##trophy_delete", nullptr, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
                ImGui::SetNextWindowBgAlpha(0.999f);
                ImGui::SetNextWindowPos(ImVec2(WINDOW_POS.x + (WINDOW_SIZE.x / 2.f) - (POPUP_SIZE.x / 2.f), WINDOW_POS.y + (WINDOW_SIZE.y / 2.f) - (POPUP_SIZE.y / 2.f)), ImGuiCond_Always);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.f * SCALE.x);
                ImGui::BeginChild("##trophy_delete_child", POPUP_SIZE, ImGuiChildFlags_Borders, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 10.f * SCALE.x);
                const ImVec2 ICON_POS(48.f * SCALE.x, 28.f * SCALE.y);
                if (gui.trophy_np_com_id_list_icons[delete_np_com_id].contains("global")) {
                    ImGui::SetCursorPos(ICON_POS);
                    ImGui::Image(gui.trophy_np_com_id_list_icons[delete_np_com_id]["global"], SIZE_ICON_LIST);
                }
                const auto PADDING = (20.f * SCALE.x);
                ImGui::SetWindowFontScale(1.5f * RES_SCALE.x);
                const auto CALC_TITLE = ImGui::CalcTextSize(np_com_id_info[delete_np_com_id].name["global"].c_str(), nullptr, false, POPUP_SIZE.x - SIZE_ICON_LIST.x - ICON_POS.x - PADDING).y / 2.f;
                ImGui::SetCursorPos(ImVec2(ICON_POS.x + SIZE_ICON_LIST.x + PADDING, ICON_POS.y + (SIZE_ICON_LIST.y / 2.f) - CALC_TITLE));
                ImGui::PushTextWrapPos(POPUP_SIZE.x - PADDING);
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", np_com_id_info[delete_np_com_id].name["global"].c_str());
                ImGui::PopTextWrapPos();
                ImGui::SetWindowFontScale(1.4f * RES_SCALE.x);
                const auto delete_str = lang["trophy_deleted"].c_str();
                ImGui::SetCursorPos(ImVec2(POPUP_SIZE.x / 2 - ImGui::CalcTextSize(delete_str, 0, false, POPUP_SIZE.x - (108.f * SCALE.x)).x / 2, (POPUP_SIZE.y / 2) + 10));
                ImGui::PushTextWrapPos(POPUP_SIZE.x - (54.f * SCALE.x));
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", delete_str);
                ImGui::PopTextWrapPos();
                ImGui::SetCursorPos(ImVec2((POPUP_SIZE.x / 2) - (BUTTON_SIZE.x + (20.f * SCALE.x)), POPUP_SIZE.y - BUTTON_SIZE.y - (22.0f * SCALE.y)));
                if (ImGui::Button(::lang::get(::lang::str::cancel).c_str(), BUTTON_SIZE) || ImGui_ImplSdl_IsPhysicalKeyPressed(emuenv.cfg.keyboard_button_circle))
                    delete_np_com_id.clear();
                ImGui::SameLine(0, 20.f * SCALE.x);
                if (ImGui::Button(::lang::get(::lang::str::ok).c_str(), BUTTON_SIZE) || ImGui_ImplSdl_IsPhysicalKeyPressed(emuenv.cfg.keyboard_button_cross)) {
                    auto &context = np_com_id_info[delete_np_com_id].collection.context;
                    if (remove_trophy_title_data(delete_np_com_id, context, TROPHY_PATH, LEGACY_TROPHY_PATH)) {
                        const auto np_com_id_index = std::ranges::find_if(np_com_id_list, [&](const NPComIdSort &np_com) {
                            return np_com.id == delete_np_com_id;
                        });
                        if (np_com_id_index != np_com_id_list.end())
                            np_com_id_list.erase(np_com_id_index);
                        np_com_id_info.erase(delete_np_com_id);
                        gui.trophy_np_com_id_list_icons[delete_np_com_id]["global"] = {};
                        gui.trophy_np_com_id_list_icons.erase(delete_np_com_id);
                    }
                    delete_np_com_id.clear();
                }
                ImGui::PopStyleVar();
                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::End();
            }

            // Select Np Com ID
            ImGui::Columns(3, nullptr, false);
            ImGui::SetColumnWidth(0, SIZE_ICON_LIST.x + (10.f * SCALE.x));
            ImGui::SetColumnWidth(1, 350.f * SCALE.x);
            for (const auto &np_com : np_com_id_list) {
                if (!search_bar.PassFilter(np_com.name.c_str()))
                    continue;
                ImGui::PushID(np_com.id.c_str());
                if (gui.trophy_np_com_id_list_icons[np_com.id].contains("global"))
                    ImGui::Image(gui.trophy_np_com_id_list_icons[np_com.id]["global"], SIZE_ICON_LIST);
                ImGui::NextColumn();
                ImGui::SetWindowFontScale(1.3f * RES_SCALE.x);
                const auto Title_POS = ImGui::GetCursorPos();
                if (ImGui::Selectable("##trophy_collection_title", false, ImGuiSelectableFlags_SpanAllColumns, ImVec2(0, SIZE_ICON_LIST.y))) {
                    np_com_id_selected = np_com.id;
                    if (!np_com_id_info[np_com_id_selected].collection.context.group_count) {
                        group_id_selected = "-1";
                        get_trophy_list(gui, np_com.id, "-1");
                    }
                    scroll_pos[ScrollType::NPCom] = ImGui::GetScrollY();
                    ImGui::SetScrollY(0.f);
                }

                // Trophy Context Menu
                if (ImGui::BeginPopupContextItem("##trophy_context_menu")) {
                    if (ImGui::MenuItem(lang["delete_trophy"].c_str()))
                        delete_np_com_id = np_com.id;
                    ImGui::EndPopup();
                }

                const auto TITLE_PADDING = ImGui::GetStyle().FramePadding;
                draw_ellipsis_text(np_com.name,
                    (350.f * SCALE.x) - (2.f * TITLE_PADDING.x),
                    ImVec2(Title_POS.x + TITLE_PADDING.x, Title_POS.y + TITLE_PADDING.y),
                    ImVec2(-1.f, 1.f), GUI_COLOR_TEXT, 1);

                ImGui::SetCursorPosY(Title_POS.y + (50.f * SCALE.y));
                ImGui::SetWindowFontScale(1.f * RES_SCALE.x);
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, GUI_PROGRESS_BAR);
                ImGui::ProgressBar(np_com.progress / 100.f, ImVec2(200 * SCALE.x, 15.f * SCALE.y), "");
                ImGui::PopStyleColor();
                ImGui::SameLine(0.f, (10.f * SCALE.x));
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() - (6.f * SCALE.y));
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", std::to_string(np_com.progress).append("%").c_str());
                ImGui::NextColumn();
                ImGui::SetWindowFontScale(1.4f * RES_SCALE.x);
                const auto count_cursor_screen_pos = ImGui::GetCursorScreenPos();
                const ImVec2 count_box_size(220.f * SCALE.x, 70.f * SCALE.y);
                const ImVec2 count_box_pos_min(count_cursor_screen_pos.x + (30.f * SCALE.x),
                    count_cursor_screen_pos.y + ((SIZE_ICON_LIST.y - count_box_size.y) / 2.f));
                const ImVec2 count_box_pos_max(count_box_pos_min.x + count_box_size.x,
                    count_box_pos_min.y + count_box_size.y);
                ImGui::GetWindowDrawList()->AddRect(count_box_pos_min, count_box_pos_max,
                    IM_COL32(255, 255, 255, 255), 10.f * SCALE.x);
                ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.6f, 0.5f));
                ImGui::Selectable(np_com_id_info[np_com.id].unlocked_type_count["global"]["general"].c_str(), false, ImGuiSelectableFlags_SpanAllColumns, ImVec2(0, SIZE_ICON_LIST.y));
                ImGui::PopID();
                ImGui::PopStyleVar();
                ImGui::NextColumn();
            }
            ImGui::Columns(1);
        } else {
            // Select Group ID
            if (group_id_selected.empty()) {
                if (gui.trophy_np_com_id_list_icons[np_com_id_selected].contains("global"))
                    ImGui::Image(gui.trophy_np_com_id_list_icons[np_com_id_selected]["global"], SIZE_ICON_LIST);
                ImGui::SameLine();
                ImGui::SetWindowFontScale(1.3f * RES_SCALE.x);
                const auto TITLE_POS = ImGui::GetCursorPos();
                const auto TITLE_PADDING = ImGui::GetStyle().FramePadding;
                const auto TITLE_WIDTH = ImGui::GetContentRegionAvail().x - (2.f * TITLE_PADDING.x);
                if (ImGui::Selectable("##trophy_collection_global_title", false, ImGuiSelectableFlags_SpanAllColumns, ImVec2(0, SIZE_ICON_LIST.y))) {
                    group_id_selected = "global";
                    detail_np_com_id = true;
                }
                const auto &title = np_com_id_info[np_com_id_selected].name_single_line["global"];
                draw_ellipsis_text(title, TITLE_WIDTH,
                    ImVec2(TITLE_POS.x + TITLE_PADDING.x, TITLE_POS.y + (SIZE_ICON_LIST.y / 2.f)),
                    ImVec2(-1.f, 0.f), GUI_COLOR_TEXT, 1);
                ImGui::SetCursorPosY(TITLE_POS.y + SIZE_ICON_LIST.y + ImGui::GetStyle().ItemSpacing.y);
                ImGui::Columns(4, nullptr, false);
                ImGui::SetColumnWidth(0, 30.f * SCALE.x);
                ImGui::SetColumnWidth(1, SIZE_ICON_LIST.x + (10.f * SCALE.x));
                ImGui::SetColumnWidth(2, 375.f * SCALE.x);
                for (const auto &group_id : np_com_id_info[np_com_id_selected].group_id) {
                    ImGui::SetCursorPos(ImVec2(ImGui::GetCursorPosX() + (10.f * SCALE.x) - (ImGui::CalcTextSize("+").x / 2.f), ImGui::GetCursorPosY() + (SIZE_ICON_LIST.y / 2.f) - (ImGui::CalcTextSize("+").y / 2.f)));
                    ImGui::TextColored(GUI_COLOR_TEXT, "%s", group_id != "-1" ? "+" : "");
                    ImGui::NextColumn();
                    const auto &group_icon_id = group_id == "-1" ? "global" : group_id;
                    if (gui.trophy_np_com_id_list_icons[np_com_id_selected].contains(group_icon_id))
                        ImGui::Image(gui.trophy_np_com_id_list_icons[np_com_id_selected][group_icon_id], SIZE_ICON_LIST);
                    ImGui::NextColumn();
                    ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.f, 0.2f));
                    const auto Title_POS = ImGui::GetCursorPosY();
                    ImGui::PushID(group_id.c_str());
                    if (ImGui::Selectable(np_com_id_info[np_com_id_selected].name[group_id].c_str(), false, ImGuiSelectableFlags_SpanAllColumns, ImVec2(0, SIZE_ICON_LIST.y))) {
                        group_id_selected = group_id;
                        get_trophy_list(gui, np_com_id_selected, group_id);
                        scroll_pos[ScrollType::Group] = ImGui::GetScrollY();
                        ImGui::SetScrollY(0.f);
                    }
                    ImGui::PopID();
                    ImGui::PopStyleVar();
                    ImGui::SetCursorPosY(Title_POS + (50.f * SCALE.y));
                    ImGui::SetWindowFontScale(1.f * RES_SCALE.x);
                    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, GUI_PROGRESS_BAR);
                    ImGui::ProgressBar(np_com_id_info[np_com_id_selected].progress[group_id] / 100.f, ImVec2(200 * SCALE.x, 15.f * SCALE.y), "");
                    ImGui::PopStyleColor();
                    ImGui::SameLine(0.f, (10.f * SCALE.x));
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - (6.f * SCALE.y));
                    ImGui::TextColored(GUI_COLOR_TEXT, "%s", std::to_string(np_com_id_info[np_com_id_selected].progress[group_id]).append("%").c_str());
                    ImGui::NextColumn();
                    const auto group_count_cursor_screen_pos = ImGui::GetCursorScreenPos();
                    const ImVec2 group_count_box_size(220.f * SCALE.x, 70.f * SCALE.y);
                    const ImVec2 group_count_box_pos_min(group_count_cursor_screen_pos.x - (25.f * SCALE.x),
                        group_count_cursor_screen_pos.y + ((SIZE_ICON_LIST.y - group_count_box_size.y) / 2.f));
                    const ImVec2 group_count_box_pos_max(group_count_box_pos_min.x + group_count_box_size.x,
                        group_count_box_pos_min.y + group_count_box_size.y);
                    ImGui::GetWindowDrawList()->AddRect(group_count_box_pos_min, group_count_box_pos_max,
                        IM_COL32(255, 255, 255, 255), 10.f * SCALE.x);
                    ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.f, 0.5f));
                    ImGui::SetWindowFontScale(1.4f * RES_SCALE.x);
                    ImGui::Selectable(np_com_id_info[np_com_id_selected].unlocked_type_count[group_id]["general"].c_str(),
                        false, ImGuiSelectableFlags_SpanAllColumns, ImVec2(0, SIZE_ICON_LIST.y));
                    ImGui::SameLine(0.f, 25.f * SCALE.x);
                    ImGui::Selectable(">", false, ImGuiSelectableFlags_SpanAllColumns, ImVec2(0, SIZE_ICON_LIST.y));
                    ImGui::PopStyleVar();
                    ImGui::NextColumn();
                }
                // Detail of Np Com ID
            } else if (detail_np_com_id) {
                ImGui::SetWindowFontScale(1.5f * RES_SCALE.x);
                const auto &detail_icon_id = group_id_selected == "-1" ? "global" : group_id_selected;
                if (gui.trophy_np_com_id_list_icons[np_com_id_selected].contains(detail_icon_id))
                    ImGui::Image(gui.trophy_np_com_id_list_icons[np_com_id_selected][detail_icon_id], SIZE_ICON_LIST);
                const auto CALC_NAME = ImGui::CalcTextSize(np_com_id_info[np_com_id_selected].name[group_id_selected].c_str(), nullptr, false, SIZE_INFO.x - SIZE_TROPHY_LIST.x - 48.f).y / 2.f;
                ImGui::SetCursorPos(ImVec2(SIZE_ICON_LIST.x + 20.f, (SIZE_ICON_LIST.y / 2.f) - CALC_NAME));
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + SIZE_INFO.x - SIZE_TROPHY_LIST.x - (48.f * SCALE.x));
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", np_com_id_info[np_com_id_selected].name[group_id_selected].c_str());
                ImGui::PopTextWrapPos();
                ImGui::SetCursorPosY(SIZE_ICON_LIST.y + (20.f * SCALE.y));
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang["progress"].c_str());
                ImGui::SameLine(260.f * SCALE.x);
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", std::to_string(np_com_id_info[np_com_id_selected].progress[group_id_selected]).append("%").c_str());
                ImGui::SameLine(360 * SCALE.x);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (6.f * SCALE.y));
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, GUI_PROGRESS_BAR);
                ImGui::ProgressBar(np_com_id_info[np_com_id_selected].progress[group_id_selected] / 100.f, ImVec2(200 * SCALE.x, 15.f * SCALE.y), "");
                ImGui::PopStyleColor();
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (30.f * SCALE.y));
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang["trophies"].c_str());
                ImGui::SameLine(260.f * SCALE.x);
                ImGui::TextColored(GUI_COLOR_TEXT, "%d/%d", np_com_id_info[np_com_id_selected].unlocked_count[group_id_selected], np_com_id_info[np_com_id_selected].trophy_count_by_group[group_id_selected]);
                ImGui::SetCursorPos(ImVec2(260.f * SCALE.x, ImGui::GetCursorPosY() + (4.f * SCALE.y)));
                if (has_all_grade_icons)
                    draw_unlocked_group_count_icons(np_com_id_selected, group_id_selected);
                else
                    ImGui::TextColored(GUI_COLOR_TEXT, "%s", np_com_id_info[np_com_id_selected].unlocked_type_count[group_id_selected]["detail"].c_str());
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (45.f * SCALE.y));
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang["updated"].c_str());
                ImGui::SameLine(260.f * SCALE.x);
                auto DATE_TIME = get_date_time(gui, emuenv, np_com_id_info[np_com_id_selected].updated);
                ImGui::TextColored(GUI_COLOR_TEXT, "%s %s", DATE_TIME[DateTime::DATE_MINI].c_str(), DATE_TIME[DateTime::CLOCK].c_str());
                if (is_12_hour_format) {
                    ImGui::SameLine();
                    ImGui::TextColored(GUI_COLOR_TEXT, "%s", DATE_TIME[DateTime::DAY_MOMENT].c_str());
                }
                ImGui::PushTextWrapPos(SIZE_INFO.x - 40.f);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (35.f * SCALE.y));
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang["details"].c_str());
                ImGui::SameLine(260.f * SCALE.x);
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", np_com_id_info[np_com_id_selected].detail[group_id_selected].c_str());
                ImGui::PopTextWrapPos();
                // Select Trophy
            } else if (trophy_id_selected.empty()) {
                const auto &group_icon_id = group_id_selected == "-1" ? "global" : group_id_selected;
                if (gui.trophy_np_com_id_list_icons[np_com_id_selected].contains(group_icon_id))
                    ImGui::Image(gui.trophy_np_com_id_list_icons[np_com_id_selected][group_icon_id], SIZE_ICON_LIST);
                ImGui::SameLine();
                ImGui::SetWindowFontScale(1.6f * RES_SCALE.x);
                const auto TITLE_POS = ImGui::GetCursorPos();
                const auto TITLE_PADDING = ImGui::GetStyle().FramePadding;
                const auto TITLE_WIDTH = ImGui::GetContentRegionAvail().x - (2.f * TITLE_PADDING.x);
                if (ImGui::Selectable("##trophy_collection_selected_title", false, ImGuiSelectableFlags_SpanAllColumns, ImVec2(0, SIZE_ICON_LIST.y)))
                    detail_np_com_id = true;
                const auto &title = np_com_id_info[np_com_id_selected].name_single_line[group_id_selected];
                draw_ellipsis_text(title, TITLE_WIDTH,
                    ImVec2(TITLE_POS.x + TITLE_PADDING.x, TITLE_POS.y + (SIZE_ICON_LIST.y / 2.f)),
                    ImVec2(-1.f, 0.f), GUI_COLOR_TEXT, 1);
                ImGui::SetCursorPosY(TITLE_POS.y + SIZE_ICON_LIST.y + ImGui::GetStyle().ItemSpacing.y);
                ImGui::Columns(4, nullptr, false);
                ImGui::SetColumnWidth(0, 30.f * SCALE.x);
                ImGui::SetColumnWidth(1, SIZE_TROPHY_LIST.x + (15.f * SCALE.x));
                ImGui::SetColumnWidth(2, 40.f * SCALE.x);
                for (const auto &trophy : trophy_list) {
                    ImGui::NextColumn();
                    ImGui::SetWindowFontScale(1.2f * RES_SCALE.x);
                    if (trophy_info[trophy.id].earned)
                        ImGui::Image(gui.trophy_list[trophy.id], SIZE_TROPHY_LIST);
                    else {
                        const auto icon_pos = ImGui::GetCursorPos();
                        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.f, 0.5f));
                        ImGui::PushID(trophy.id.c_str());
                        if (ImGui::Selectable("##locked_trophy", false, ImGuiSelectableFlags_SpanAllColumns, ImVec2(0.f, SIZE_TROPHY_LIST.y))) {
                            trophy_id_selected = trophy.id;
                            scroll_pos[ScrollType::Trophy] = ImGui::GetScrollY();
                        }
                        ImGui::PopID();
                        ImGui::PopStyleVar();
                        if (gui.vita_icons.contains("trophy_locked")) {
                            const ImVec2 LOCKED_SIZE(64.f * SCALE.x, 64.f * SCALE.y);
                            ImGui::SetCursorPos(ImVec2(icon_pos.x + (SIZE_TROPHY_LIST.x - LOCKED_SIZE.x) / 2.f, icon_pos.y + (SIZE_TROPHY_LIST.y - LOCKED_SIZE.y) / 2.f));
                            ImGui::Image(gui.vita_icons["trophy_locked"], LOCKED_SIZE);
                        } else {
                            const auto LOCKED_SIZE = ImGui::CalcTextSize(lang["locked"].c_str());
                            ImGui::SetCursorPos(ImVec2(icon_pos.x + (SIZE_TROPHY_LIST.x - LOCKED_SIZE.x) / 2.f, icon_pos.y + (SIZE_TROPHY_LIST.y - LOCKED_SIZE.y) / 2.f));
                            ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang["locked"].c_str());
                        }
                        ImGui::SetCursorPosY(icon_pos.y + SIZE_TROPHY_LIST.y + ImGui::GetStyle().ItemSpacing.y);
                    }
                    ImGui::NextColumn();
                    const auto hidden_trophy = (!trophy_info[trophy.id].earned && (trophy_info[trophy.id].hidden == "yes"));
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (10.f * SCALE.y));
                    const auto trophy_grade_name = get_grade_icon_str(trophy.id);
                    if (gui.vita_icons.contains(trophy_grade_name)) {
                        const ImVec2 ICON_SIZE = !hidden_trophy || show_hidden_trophy ? ImVec2(32.f * SCALE.x, 32.f * SCALE.y) : ImVec2(27.f * SCALE.x, 27.f * SCALE.y);
                        ImGui::Image(gui.vita_icons[trophy_grade_name], ICON_SIZE);
                    } else
                        ImGui::TextColored(GUI_COLOR_TEXT, "%s", hidden_trophy && !show_hidden_trophy ? "?" : trophy_info[trophy.id].type["general"].c_str());
                    ImGui::NextColumn();
                    ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.f, 0.2f));
                    const auto name_pos = ImGui::GetCursorPosY();
                    if (ImGui::Selectable(hidden_trophy && !show_hidden_trophy ? hidden_trophy_str : trophy.name.c_str(), false, ImGuiSelectableFlags_SpanAllColumns, ImVec2(0.f, SIZE_TROPHY_LIST.y)))
                        trophy_id_selected = trophy.id;
                    ImGui::PopStyleVar();
                    if (!hidden_trophy || show_hidden_trophy) {
                        ImGui::SetCursorPosY(name_pos + (40.f * SCALE.y));
                        ImGui::SetWindowFontScale(1.0f * RES_SCALE.x);
                        ImGui::Text("%s", trophy_info[trophy.id].detail.c_str());
                    }
                    ImGui::NextColumn();
                }
                ImGui::Columns(1);
            } else {
                // Detail Trophy
                ImGui::SetWindowFontScale(1.5f * RES_SCALE.x);
                if (trophy_info[trophy_id_selected].earned)
                    ImGui::Image(gui.trophy_list[trophy_id_selected], SIZE_TROPHY_LIST);
                else {
                    ImGui::SetCursorPosY((SIZE_TROPHY_LIST.y / 2.f) - (15.f * SCALE.y));
                    ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang["locked"].c_str());
                }
                const auto hidden_trophy = (!trophy_info[trophy_id_selected].earned && (trophy_info[trophy_id_selected].hidden == "yes"));
                const auto selected_trophy_str = hidden_trophy && !show_hidden_trophy ? hidden_trophy_str : trophy_info[trophy_id_selected].name.c_str();
                const auto CALC_NAME = ImGui::CalcTextSize(selected_trophy_str, nullptr, false, SIZE_INFO.x - SIZE_TROPHY_LIST.x - 48.f).y / 2.f;
                ImGui::SetCursorPos(ImVec2(SIZE_TROPHY_LIST.x + 20.f, (SIZE_TROPHY_LIST.y / 2.f) - CALC_NAME));
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + SIZE_INFO.x - SIZE_TROPHY_LIST.x - (48.f * SCALE.x));
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", selected_trophy_str);
                ImGui::PopTextWrapPos();
                const auto TROPHY_GRADE_STR_POS_Y = SIZE_TROPHY_LIST.y + (25.f * SCALE.y);
                ImGui::SetCursorPosY(TROPHY_GRADE_STR_POS_Y);
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang["grade"].c_str());
                const ImVec2 TROHY_GRADE_POS(250.f * SCALE.x, TROPHY_GRADE_STR_POS_Y);
                ImGui::SetCursorPos(TROHY_GRADE_POS);
                const auto trophy_grade_name = get_grade_icon_str(trophy_id_selected);
                if (gui.vita_icons.contains(trophy_grade_name)) {
                    const ImVec2 ICON_SIZE = !hidden_trophy || show_hidden_trophy ? ImVec2(32.f * SCALE.x, 32.f * SCALE.y) : ImVec2(27.f * SCALE.x, 27.f * SCALE.y);
                    const ImVec2 ICON_POS(TROHY_GRADE_POS.x - (ICON_SIZE.x / 8.f), TROHY_GRADE_POS.y - (ICON_SIZE.y / 8.f));
                    ImGui::SetCursorPos(ICON_POS);
                    ImGui::Image(gui.vita_icons[trophy_grade_name], ICON_SIZE);
                    ImGui::SetCursorPos(ImVec2(TROHY_GRADE_POS.x + (30.f * SCALE.x), TROPHY_GRADE_STR_POS_Y));
                }
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", hidden_trophy && !show_hidden_trophy ? "?" : trophy_info[trophy_id_selected].type["detail"].c_str());
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (25.f * SCALE.y));
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang["earned"].c_str());
                ImGui::SameLine(250.f * SCALE.x);
                if (trophy_info[trophy_id_selected].earned && trophy_info[trophy_id_selected].has_unlocked_time) {
                    auto DATE_TIME = get_date_time(gui, emuenv, trophy_info[trophy_id_selected].unlocked_time);
                    ImGui::TextColored(GUI_COLOR_TEXT, "%s %s", DATE_TIME[DateTime::DATE_MINI].c_str(), DATE_TIME[DateTime::CLOCK].c_str());
                    if (is_12_hour_format) {
                        ImGui::SameLine();
                        ImGui::TextColored(GUI_COLOR_TEXT, "%s", DATE_TIME[DateTime::DAY_MOMENT].c_str());
                    }
                } else if (trophy_info[trophy_id_selected].earned) {
                    ImGui::TextColored(GUI_COLOR_TEXT, "-");
                } else
                    ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang["not_earned"].c_str());
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (25.f * SCALE.y));
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", lang["details"].c_str());
                ImGui::SameLine(250.f * SCALE.x);
                ImGui::PushTextWrapPos(SIZE_INFO.x);
                ImGui::TextColored(GUI_COLOR_TEXT, "%s", hidden_trophy && !show_hidden_trophy ? "-" : trophy_info[trophy_id_selected].detail.c_str());
                ImGui::PopTextWrapPos();
            }
        }
    }
    ImGui::ScrollWhenDragging();
    ImGui::EndChild();

    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 10.f * SCALE.x);
    ImGui::SetWindowFontScale(1.2f * RES_SCALE.x);
    const ImVec2 SMALL_BUTTON_SIZE(60.f * SCALE.x, 40.f * SCALE.y);
    const ImVec2 SMALL_BUTTON_POS(8.f * SCALE.x, WINDOW_SIZE.y - (52.f * SCALE.y));

    // Back
    ImGui::SetCursorPos(SMALL_BUTTON_POS);
    if (ImGui::Button("<<", SMALL_BUTTON_SIZE) || ImGui_ImplSdl_IsPhysicalKeyPressed(emuenv.cfg.keyboard_button_circle)) {
        if (!np_com_id_selected.empty()) {
            if (detail_np_com_id) {
                detail_np_com_id = false;
                if (group_id_selected == "global")
                    group_id_selected.clear();
            } else if (!trophy_id_selected.empty()) {
                trophy_id_selected.clear();
                scroll_type = ScrollType::Trophy;
                set_scroll_pos = true;
            } else if (!group_id_selected.empty()) {
                group_id_selected.clear();
                if (!np_com_id_info[np_com_id_selected].collection.context.group_count) {
                    np_com_id_selected.clear();
                    scroll_type = ScrollType::NPCom;
                } else
                    scroll_type = ScrollType::Group;
                set_scroll_pos = true;
            } else {
                np_com_id_selected.clear();
                scroll_type = ScrollType::NPCom;
                set_scroll_pos = true;
            }
        } else
            close_system_app(gui, emuenv);
    }

    // Sort
    if (trophy_id_selected.empty() && !detail_np_com_id && (np_com_id_selected.empty() || !group_id_selected.empty())) {
        ImGui::SetCursorPos(ImVec2(WINDOW_SIZE.x - (SMALL_BUTTON_SIZE.x + SMALL_BUTTON_POS.x), SMALL_BUTTON_POS.y));
        if (ImGui::Button("...", SMALL_BUTTON_SIZE) || ImGui_ImplSdl_IsPhysicalKeyPressed(emuenv.cfg.keyboard_button_triangle))
            ImGui::OpenPopup("...");
        if (ImGui::BeginPopup("...", ImGuiWindowFlags_NoMove)) {
            ImGui::TextColored(GUI_COLOR_TEXT_TITLE, "%s", lang["sort"].c_str());
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            if (np_com_id_selected.empty()) {
                if (ImGui::MenuItem(lang["updated"].c_str(), nullptr, np_com_id_sort == NpComIdSortType::UPDATED)) {
                    std::sort(np_com_id_list.begin(), np_com_id_list.end(), [](const auto &ta, const auto &tb) {
                        return ta.updated > tb.updated;
                    });
                    np_com_id_sort = NpComIdSortType::UPDATED;
                }
                if (ImGui::MenuItem(lang["name"].c_str(), nullptr, np_com_id_sort == NpComIdSortType::NAME)) {
                    std::sort(np_com_id_list.begin(), np_com_id_list.end(), [](const auto &ta, const auto &tb) {
                        return ta.name < tb.name;
                    });
                    np_com_id_sort = NpComIdSortType::NAME;
                }
                if (ImGui::MenuItem(lang["progress"].c_str(), nullptr, np_com_id_sort == NpComIdSortType::PROGRESS)) {
                    std::sort(np_com_id_list.begin(), np_com_id_list.end(), [](const auto &ta, const auto &tb) {
                        return ta.progress > tb.progress;
                    });
                    np_com_id_sort = NpComIdSortType::PROGRESS;
                }
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();
                if (ImGui::MenuItem(lang["sync_with_server"].c_str())) {
                    start_collection_trophy_sync(emuenv);
                    ImGui::CloseCurrentPopup();
                }
                const auto zero_progress_ids = zero_progress_trophy_ids();
                if (ImGui::MenuItem(lang["delete_zero_progress"].c_str(), nullptr, false,
                        !zero_progress_ids.empty())) {
                    zero_progress_delete_ids = zero_progress_ids;
                    trophy_dialog_state = TrophyDialogState::DELETE_ZERO_PROGRESS;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();
                if (ImGui::Button(gui.lang.indicator["delete_all"].c_str())) {
                    trophy_dialog_state = TrophyDialogState::DELETE_ALL;
                    ImGui::CloseCurrentPopup();
                }
            } else {
                if (ImGui::MenuItem(lang["original"].c_str(), nullptr, trophy_sort == TrophySortType::ORIGINAL)) {
                    std::sort(trophy_list.begin(), trophy_list.end(), [](const auto &ta, const auto &tb) {
                        return ta.id < tb.id;
                    });
                    trophy_sort = TrophySortType::ORIGINAL;
                }
                if (ImGui::MenuItem(lang["earned"].c_str(), nullptr, trophy_sort == TrophySortType::EARNED)) {
                    std::sort(trophy_list.begin(), trophy_list.end(), [](const auto &ta, const auto &tb) {
                        return ta.earned > tb.earned;
                    });
                    trophy_sort = TrophySortType::EARNED;
                }
                if (ImGui::MenuItem(lang["grade"].c_str(), nullptr, trophy_sort == TrophySortType::GRADE)) {
                    std::sort(trophy_list.begin(), trophy_list.end(), [](const auto &ta, const auto &tb) {
                        return ta.grade < tb.grade;
                    });
                    trophy_sort = TrophySortType::GRADE;
                }
                if (ImGui::MenuItem(lang["name"].c_str(), nullptr, trophy_sort == TrophySortType::NAME)) {
                    std::sort(trophy_list.begin(), trophy_list.end(), [](const auto &ta, const auto &tb) {
                        return ta.name < tb.name;
                    });
                    trophy_sort = TrophySortType::NAME;
                }
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();
                ImGui::TextColored(GUI_COLOR_TEXT_TITLE, "%s", lang["advance"].c_str());
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();
                if (ImGui::MenuItem(lang["show_hidden"].c_str(), nullptr, show_hidden_trophy))
                    show_hidden_trophy = !show_hidden_trophy;
            }
            ImGui::EndPopup();
        }
    }
    ImGui::SetWindowFontScale(1.f);
    ImGui::PopStyleVar();

    if (trophy_dialog_state != TrophyDialogState::NONE) {
        const auto sync_popup_size = ImVec2(760.f * SCALE.x, 440.f * SCALE.y);
        const auto sync_button_size = ImVec2(320.f * SCALE.x, 46.f * SCALE.y);
        const auto popup_pos = ImVec2(VIEWPORT_POS.x + ((VIEWPORT_SIZE.x - sync_popup_size.x) / 2.f),
            VIEWPORT_POS.y + ((VIEWPORT_SIZE.y - sync_popup_size.y) / 2.f));
        ImGui::SetNextWindowPos(VIEWPORT_POS, ImGuiCond_Always);
        ImGui::SetNextWindowSize(VIEWPORT_SIZE, ImGuiCond_Always);
        ImGui::Begin("##trophy_dialog_overlay", nullptr,
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground);
        if (trophy_dialog_state == TrophyDialogState::SYNC_TROPHY) {
            ImGui::SetNextWindowPos(popup_pos, ImGuiCond_Always);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 15.f * SCALE.x);
            ImGui::BeginChild("##sync_trophy_popup", sync_popup_size, ImGuiChildFlags_Borders,
                ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
            ImGui::SetWindowFontScale(1.4f * RES_SCALE.x);
            const auto progress = std::clamp(sync_progress.load(), 0.f, 1.f);
            std::string error_text;
            {
                std::lock_guard lock(sync_error_mutex);
                error_text = sync_error;
            }
            const auto has_error = !error_text.empty();
            const auto progress_label = has_error ? error_text.c_str()
                                                  : gui.lang.trophy_collection["syncing_trophy"].c_str();
            ImGui::SetCursorPos(ImVec2(52.f * SCALE.x, 104.f * SCALE.y));
            ImGui::PushTextWrapPos(sync_popup_size.x - (52.f * SCALE.x));
            ImGui::TextColored(GUI_COLOR_TEXT, "%s", progress_label);
            ImGui::PopTextWrapPos();
            const auto progress_bar_size = ImVec2(560.f * SCALE.x, 12.f * SCALE.y);
            ImGui::SetCursorPos(ImVec2((sync_popup_size.x - progress_bar_size.x) / 2.f,
                (sync_popup_size.y / 2.f) - progress_bar_size.y));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 10.f * SCALE.x);
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, GUI_PROGRESS_BAR);
            ImGui::ProgressBar(progress, progress_bar_size, "");
            ImGui::PopStyleColor();
            ImGui::PopStyleVar();
            const auto progress_text = std::to_string(static_cast<uint32_t>(progress * 100.f)) + "%";
            ImGui::SetCursorPos(ImVec2(sync_popup_size.x / 2.f - ImGui::CalcTextSize(progress_text.c_str()).x / 2.f,
                (sync_popup_size.y / 2.f) + (18.f * SCALE.y)));
            ImGui::TextColored(GUI_COLOR_TEXT, "%s", progress_text.c_str());

            if (progress >= 1.f) {
                if (!sync_refresh_pending) {
                    sync_refresh_pending = true;
                    if (!sync_downloaded.empty())
                        refresh_synced_trophies(gui, emuenv);
                }
                if (!has_error) {
                    if (std::chrono::steady_clock::now() - sync_start_time >= std::chrono::milliseconds(900))
                        trophy_dialog_state = TrophyDialogState::NONE;
                } else {
                    ImGui::SetCursorPos(ImVec2((sync_popup_size.x - sync_button_size.x) / 2.f,
                        sync_popup_size.y - sync_button_size.y - (24.f * SCALE.y)));
                    if (ImGui::Button(::lang::get(::lang::str::ok).c_str(), sync_button_size))
                        trophy_dialog_state = TrophyDialogState::NONE;
                }
            } else {
                ImGui::SetCursorPos(ImVec2((sync_popup_size.x - sync_button_size.x) / 2.f,
                    sync_popup_size.y - sync_button_size.y - (24.f * SCALE.y)));
                if (ImGui::Button(::lang::get(::lang::str::cancel).c_str(), sync_button_size)) {
                    sync_cancel.store(true);
                    trophy_dialog_state = TrophyDialogState::NONE;
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
        } else {
            const auto delete_popup_pos = ImVec2(WINDOW_POS.x + (WINDOW_SIZE.x - POPUP_SIZE.x) / 2.f,
                WINDOW_POS.y + (WINDOW_SIZE.y - POPUP_SIZE.y) / 2.f);
            ImGui::SetNextWindowPos(delete_popup_pos, ImGuiCond_Always);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 15.f * SCALE.x);
            ImGui::BeginChild("##delete_all_popup", POPUP_SIZE, ImGuiChildFlags_Borders,
                ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
            ImGui::SetWindowFontScale(1.4f * RES_SCALE.x);
            const auto confirmation_text = trophy_dialog_state == TrophyDialogState::DELETE_ALL
                ? gui.lang.trophy_collection["all_trophy_deleted"]
                : fmt::format(fmt::runtime(gui.lang.trophy_collection["delete_zero_progress_confirmation"]),
                      zero_progress_delete_ids.size());
            ImGui::SetCursorPos(ImVec2(POPUP_SIZE.x / 2.f
                    - ImGui::CalcTextSize(confirmation_text.c_str(), nullptr, false, POPUP_SIZE.x - (108.f * SCALE.x)).x / 2.f,
                (POPUP_SIZE.y / 2.f) - (46.f * SCALE.y)));
            ImGui::PushTextWrapPos(POPUP_SIZE.x - (54.f * SCALE.x));
            ImGui::TextColored(GUI_COLOR_TEXT, "%s", confirmation_text.c_str());
            ImGui::PopTextWrapPos();
            ImGui::SetCursorPos(ImVec2((POPUP_SIZE.x / 2.f) - (BUTTON_SIZE.x + (20.f * SCALE.x)),
                POPUP_SIZE.y - BUTTON_SIZE.y - (24.f * SCALE.y)));
            if (ImGui::Button(::lang::get(::lang::str::cancel).c_str(), BUTTON_SIZE)
                || ImGui_ImplSdl_IsPhysicalKeyPressed(emuenv.cfg.keyboard_button_circle)) {
                trophy_dialog_state = TrophyDialogState::NONE;
                zero_progress_delete_ids.clear();
            }
            ImGui::SameLine(0, 20.f * SCALE.x);
            if (ImGui::Button(::lang::get(::lang::str::ok).c_str(), BUTTON_SIZE)
                || ImGui_ImplSdl_IsPhysicalKeyPressed(emuenv.cfg.keyboard_button_cross)) {
                if (trophy_dialog_state == TrophyDialogState::DELETE_ALL) {
                    std::error_code remove_error;
                    fs::remove_all(TROPHY_PATH, remove_error);
                    if (!remove_error)
                        fs::remove_all(LEGACY_TROPHY_PATH, remove_error);
                    if (remove_error)
                        LOG_ERROR("Failed to remove all trophy data: {}", remove_error.message());
                    else
                        LOG_INFO("All trophies successfully deleted.");
                } else {
                    size_t removed_count = 0;
                    std::vector<std::string> removable_ids;
                    removable_ids.reserve(zero_progress_delete_ids.size());
                    for (const auto &np_com_id : zero_progress_delete_ids) {
                        const auto info_it = np_com_id_info.find(np_com_id);
                        if (info_it == np_com_id_info.end() || has_unlocked_trophies(info_it->second))
                            continue;
                        removable_ids.push_back(np_com_id);
                    }
                    if (!removable_ids.empty()) {
                        Context index_context{};
                        index_context.io = &emuenv.io;
                        index_context.vita_fs_path = emuenv.vita_fs_path;
                        if (!index_context.remove_trophy_user_index_entries(removable_ids)) {
                            LOG_ERROR("Failed to remove Trophy index entries for {} titles", removable_ids.size());
                        } else {
                            std::vector<std::string> removed_ids;
                            for (const auto &np_com_id : removable_ids) {
                                if (remove_trophy_title_files(np_com_id, TROPHY_PATH, LEGACY_TROPHY_PATH)) {
                                    ++removed_count;
                                    removed_ids.push_back(np_com_id);
                                }
                            }
                            const bool selected_title_removed = std::find(removed_ids.begin(), removed_ids.end(),
                                                                    np_com_id_selected)
                                != removed_ids.end();
                            for (const auto &np_com_id : removed_ids) {
                                np_com_id_info.erase(np_com_id);
                                gui.trophy_np_com_id_list_icons.erase(np_com_id);
                            }
                            np_com_id_list.erase(std::remove_if(np_com_id_list.begin(), np_com_id_list.end(),
                                                     [&removed_ids](const NPComIdSort &entry) {
                                                         return std::find(removed_ids.begin(), removed_ids.end(), entry.id)
                                                             != removed_ids.end();
                                                     }),
                                np_com_id_list.end());
                            if (selected_title_removed) {
                                np_com_id_selected.clear();
                                group_id_selected.clear();
                                trophy_id_selected.clear();
                                delete_np_com_id.clear();
                                detail_np_com_id = false;
                                gui.trophy_list.clear();
                                scroll_type = ScrollType::NPCom;
                                set_scroll_pos = true;
                            }
                        }
                    }
                    if (removed_count > 0)
                        LOG_INFO("Removed trophy data for {} titles with no unlocked trophies", removed_count);
                }
                if (trophy_dialog_state == TrophyDialogState::DELETE_ALL)
                    init_trophy_collection(gui, emuenv);
                trophy_dialog_state = TrophyDialogState::NONE;
                zero_progress_delete_ids.clear();
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
        }
        ImGui::End();
    }
    ImGui::End();
}

} // namespace gui

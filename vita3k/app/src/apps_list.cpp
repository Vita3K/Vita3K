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

#include <app/functions.h>
#include <app/state.h>
#include <config/state.h>
#include <emuenv/state.h>
#include <io/state.h>
#include <packages/sfo.h>
#include <util/fs.h>
#include <util/log.h>
#include <util/string_utils.h>

#include <pugixml.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <mutex>
#include <random>
#include <vector>

static constexpr uint32_t CACHE_VERSION = 1;

namespace app {

namespace {

struct AppCacheSource {
    std::string title_id;
    int64_t param_sfo_write_time{ -1 };
    int64_t icon_write_time{ -1 };
};

static std::string get_icon_path(const EmuEnvState &emuenv, const std::string &title_id);

static fs::path get_apps_cache_path(const EmuEnvState &emuenv) {
    return emuenv.config_path / "gui-configs" / "apps-cache.xml";
}

static int64_t get_path_write_time(const fs::path &path) {
    if (!fs::exists(path))
        return -1;

    try {
        return static_cast<int64_t>(fs::last_write_time(path).time_since_epoch().count());
    } catch (const std::exception &e) {
        LOG_WARN("Failed to read timestamp for '{}': {}", path, e.what());
        return -1;
    }
}

static std::vector<AppCacheSource> collect_app_cache_sources(const EmuEnvState &emuenv) {
    const fs::path app_path{ emuenv.vita_fs_path / "ux0/app" };
    if (!fs::exists(app_path))
        return {};

    std::vector<AppCacheSource> sources;
    for (const auto &entry : fs::directory_iterator(app_path)) {
        if (entry.path().empty() || !fs::is_directory(entry.path()))
            continue;
        if (entry.path().filename().string().ends_with("_dec"))
            continue;

        const auto title_id = entry.path().filename().generic_string();
        sources.push_back({
            .title_id = title_id,
            .param_sfo_write_time = get_path_write_time(entry.path() / "sce_sys/param.sfo"),
            .icon_write_time = get_path_write_time(entry.path() / "sce_sys/icon0.png"),
        });
    }

    std::ranges::sort(sources, [](const AppCacheSource &lhs, const AppCacheSource &rhs) {
        return lhs.title_id < rhs.title_id;
    });

    return sources;
}

static AppEntry read_app_cache_entry(const pugi::xml_node &node, const EmuEnvState &emuenv) {
    AppEntry app;
    app.app_ver = node.attribute("app_ver").as_string();
    app.category = node.attribute("category").as_string();
    app.content_id = node.attribute("content_id").as_string();
    app.addcont = node.attribute("addcont").as_string();
    app.savedata = node.attribute("savedata").as_string();
    app.parental_level = node.attribute("parental_level").as_string();
    app.stitle = node.attribute("stitle").as_string();
    app.title = node.attribute("title").as_string();
    app.title_id = node.attribute("title_id").as_string();
    app.path = node.attribute("path").as_string();
    app.icon_path = get_icon_path(emuenv, app.title_id);
    return app;
}

static void write_app_cache_entry(pugi::xml_node parent, const AppEntry &app) {
    auto node = parent.append_child("app");
    node.append_attribute("app_ver") = app.app_ver.c_str();
    node.append_attribute("category") = app.category.c_str();
    node.append_attribute("content_id") = app.content_id.c_str();
    node.append_attribute("addcont") = app.addcont.c_str();
    node.append_attribute("savedata") = app.savedata.c_str();
    node.append_attribute("parental_level") = app.parental_level.c_str();
    node.append_attribute("stitle") = app.stitle.c_str();
    node.append_attribute("title") = app.title.c_str();
    node.append_attribute("title_id") = app.title_id.c_str();
    node.append_attribute("path") = app.path.c_str();
}

static std::vector<AppCacheSource> read_app_cache_sources(const pugi::xml_node &sources_node) {
    std::vector<AppCacheSource> sources;
    for (const auto &node : sources_node.children("source")) {
        sources.push_back({
            .title_id = node.attribute("title_id").as_string(),
            .param_sfo_write_time = node.attribute("param_sfo_write_time").as_llong(-1),
            .icon_write_time = node.attribute("icon_write_time").as_llong(-1),
        });
    }
    return sources;
}

static bool cache_sources_match(const std::vector<AppCacheSource> &lhs, const std::vector<AppCacheSource> &rhs) {
    if (lhs.size() != rhs.size())
        return false;

    for (std::size_t i = 0; i < lhs.size(); ++i) {
        if ((lhs[i].title_id != rhs[i].title_id)
            || (lhs[i].param_sfo_write_time != rhs[i].param_sfo_write_time)
            || (lhs[i].icon_write_time != rhs[i].icon_write_time)) {
            return false;
        }
    }

    return true;
}

static bool write_apps_cache_file(const EmuEnvState &emuenv, const std::vector<AppEntry> &apps, const std::vector<AppCacheSource> &sources, uint32_t sys_lang) {
    const fs::path cache_path = get_apps_cache_path(emuenv);
    fs::create_directories(cache_path.parent_path());

    pugi::xml_document doc;
    auto decl = doc.append_child(pugi::node_declaration);
    decl.append_attribute("version") = "1.0";
    decl.append_attribute("encoding") = "utf-8";

    auto root = doc.append_child("apps-cache");
    root.append_attribute("cache_version") = CACHE_VERSION;
    root.append_attribute("sys_lang") = sys_lang;

    auto sources_node = root.append_child("sources");
    for (const auto &source : sources) {
        auto node = sources_node.append_child("source");
        node.append_attribute("title_id") = source.title_id.c_str();
        node.append_attribute("param_sfo_write_time") = source.param_sfo_write_time;
        node.append_attribute("icon_write_time") = source.icon_write_time;
    }

    auto apps_node = root.append_child("apps");
    for (const auto &app : apps)
        write_app_cache_entry(apps_node, app);

    if (!doc.save_file(cache_path.c_str())) {
        LOG_ERROR("Failed to write apps cache to {}", cache_path);
        return false;
    }

    return true;
}

static std::string resolve_existing_path(const EmuEnvState &emuenv, const fs::path &path) {
    if (path.empty())
        return {};

    if (path.is_absolute()) {
        if (fs::exists(path))
            return path.generic_string();
        return {};
    }

    const std::array<fs::path, 2> roots = {
        emuenv.vita_fs_path,
        emuenv.default_path,
    };

    for (const auto &root : roots) {
        if (root.empty())
            continue;

        const fs::path candidate = root / path;
        if (fs::exists(candidate))
            return candidate.generic_string();
    }

    return {};
}

static std::string get_icon_path(const EmuEnvState &emuenv, const std::string &title_id) {
    const auto rel = fs::path("ux0/app") / title_id / "sce_sys/icon0.png";
    if (const auto resolved = resolve_existing_path(emuenv, rel); !resolved.empty())
        return resolved;

    const auto default_rel = fs::path("vs0/data/internal/common/default-icon.png");
    if (const auto resolved = resolve_existing_path(emuenv, default_rel); !resolved.empty())
        return resolved;

    return {};
}

static std::vector<AppTime>::iterator find_app_time(
    AppsListState &state,
    const std::string &user_id,
    const std::string &app_path) {
    auto &v = state.app_times[user_id];
    return std::ranges::find_if(v, [&](const AppTime &t) {
        return t.app_path == app_path;
    });
}

struct SharedAppDataUsage {
    bool verified{};
    bool addcont{};
    bool savedata{};
};

static bool is_safe_app_data_id(const std::string &value) {
    const fs::path path{ value };
    return !value.empty() && value.find('\0') == std::string::npos
        && !path.is_absolute() && !path.has_root_name() && !path.has_root_directory()
        && !path.has_parent_path() && path != "." && path != "..";
}

static std::string safe_app_data_id(const std::string &value, const std::string &fallback) {
    return is_safe_app_data_id(value) ? value : fallback;
}

static SharedAppDataUsage find_shared_app_data(
    EmuEnvState &emuenv,
    const std::string &app_path,
    const std::string &addcont_id,
    const std::string &savedata_id) {
    const auto apps_path{ emuenv.vita_fs_path / "ux0/app" };
    std::error_code err{};
    fs::directory_iterator it{ apps_path, err };
    if (err) {
        LOG_WARN("Unable to verify app-data ownership in '{}': {}", apps_path, err.message());
        return {};
    }

    SharedAppDataUsage usage{};
    while (it != fs::directory_iterator{}) {
        const auto other_app_path{ it->path().filename().string() };
        if (other_app_path != app_path && !other_app_path.ends_with("_dec")) {
            const bool is_app_directory = fs::is_directory(it->path(), err);
            if (err) {
                LOG_WARN("Unable to inspect installed app '{}': {}", it->path(), err.message());
                return {};
            }

            if (is_app_directory) {
                const auto param_path = it->path() / "sce_sys/param.sfo";
                const bool has_param = fs::exists(param_path, err);
                if (err) {
                    LOG_WARN("Unable to inspect '{}': {}; preserving app data.", param_path, err.message());
                    return {};
                }
                if (has_param) {
                    vfs::FileBuffer param;
                    if (!vfs::read_app_file(param, emuenv.vita_fs_path, other_app_path, "sce_sys/param.sfo")) {
                        LOG_WARN("Unable to read '{}'; preserving addcont and savedata because ownership cannot be verified.",
                            param_path);
                        return {};
                    }

                    sfo::SfoAppInfo other_info;
                    if (!sfo::get_param_info(other_info, param, emuenv.cfg.sys_lang)) {
                        LOG_WARN("Malformed param.sfo in '{}', preserving app data.", it->path());
                        return {};
                    }
                    if (!is_safe_app_data_id(other_info.app_addcont) || !is_safe_app_data_id(other_info.app_savedata)) {
                        LOG_WARN("Invalid addcont or savedata metadata in '{}'; preserving app data.", it->path());
                        return {};
                    }

                    usage.addcont = usage.addcont
                        || string_utils::toupper(other_info.app_addcont) == string_utils::toupper(addcont_id);
                    usage.savedata = usage.savedata
                        || string_utils::toupper(other_info.app_savedata) == string_utils::toupper(savedata_id);
                }
            }
        }

        it.increment(err);
        if (err) {
            LOG_WARN("Unable to finish scanning installed apps for shared data: {}", err.message());
            return {};
        }
    }

    usage.verified = true;
    return usage;
}

} // namespace

bool init_apps_list(EmuEnvState &emuenv) {
    load_app_times(emuenv);
    if (!load_cached_apps(emuenv))
        return scan_apps(emuenv);
    return true;
}

bool scan_apps(EmuEnvState &emuenv) {
    const fs::path app_path{ emuenv.vita_fs_path / "ux0/app" };
    if (!fs::exists(app_path))
        return false;

    const auto sources = collect_app_cache_sources(emuenv);
    std::vector<AppEntry> scanned;
    scanned.reserve(sources.size());
    for (const auto &source : sources)
        scanned.push_back(read_app_info(emuenv, source.title_id));

    auto &state = emuenv.app.apps_list;

    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.apps = std::move(scanned);
    }

    save_apps_cache(emuenv);

    return true;
}

bool load_cached_apps(EmuEnvState &emuenv) {
    const fs::path cache_path = get_apps_cache_path(emuenv);
    if (!fs::exists(cache_path))
        return false;

    pugi::xml_document doc;
    if (!doc.load_file(cache_path.c_str())) {
        LOG_WARN("Apps cache at '{}' is unreadable; rebuilding.", cache_path);
        return false;
    }

    const auto root = doc.child("apps-cache");
    if (root.empty()) {
        LOG_WARN("Apps cache at '{}' is malformed; rebuilding.", cache_path);
        return false;
    }

    const uint32_t version = root.attribute("cache_version").as_uint();
    if (version != CACHE_VERSION) {
        LOG_WARN("Apps cache version mismatch (found {}, expected {}); rebuilding.", version, CACHE_VERSION);
        return false;
    }

    const uint32_t cache_lang = root.attribute("sys_lang").as_uint();
    if (cache_lang != static_cast<uint32_t>(emuenv.cfg.sys_lang)) {
        LOG_WARN("Apps cache lang {} differs from config {}; rebuilding.",
            cache_lang, static_cast<uint32_t>(emuenv.cfg.sys_lang));
        return false;
    }

    const auto current_sources = collect_app_cache_sources(emuenv);
    const auto cached_sources = read_app_cache_sources(root.child("sources"));
    if (!cache_sources_match(cached_sources, current_sources)) {
        LOG_INFO("Apps cache source metadata differs from installed content; rebuilding.");
        return false;
    }

    std::vector<AppEntry> loaded;
    for (const auto &node : root.child("apps").children("app"))
        loaded.push_back(read_app_cache_entry(node, emuenv));

    auto &state = emuenv.app.apps_list;
    std::lock_guard<std::mutex> lock(state.mutex);
    state.apps = std::move(loaded);

    return true;
}

void save_apps_cache(EmuEnvState &emuenv) {
    std::vector<AppEntry> apps;
    {
        auto &state = emuenv.app.apps_list;
        std::lock_guard<std::mutex> lock(state.mutex);
        apps = state.apps;
    }

    const auto sources = collect_app_cache_sources(emuenv);
    write_apps_cache_file(emuenv, apps, sources, static_cast<uint32_t>(emuenv.cfg.sys_lang));
}

AppEntry read_app_info(EmuEnvState &emuenv, const std::string &title_id) {
    sfo::SfoAppInfo info;
    vfs::FileBuffer param;
    if (vfs::read_app_file(param, emuenv.vita_fs_path, title_id, "sce_sys/param.sfo")
        && sfo::get_param_info(info, param, emuenv.cfg.sys_lang)) {
    } else {
        info.app_title_id = title_id;
        info.app_addcont = title_id;
        info.app_savedata = title_id;
        info.app_short_title = title_id;
        info.app_title = title_id;
        info.app_version = "0.00";
        info.app_category = "-";
        info.app_parental_level = "0";
    }

    AppEntry app;
    app.app_ver = info.app_version;
    app.category = info.app_category;
    app.content_id = info.app_content_id;
    app.addcont = info.app_addcont;
    app.savedata = info.app_savedata;
    app.parental_level = info.app_parental_level;
    app.stitle = info.app_short_title;
    app.title = info.app_title;
    app.title_id = info.app_title_id;
    app.path = title_id;
    app.icon_path = get_icon_path(emuenv, title_id);
    return app;
}

static fs::path get_app_times_path(const EmuEnvState &emuenv) {
    return emuenv.vita_fs_path / "ux0/user/time.xml";
}

void update_app(EmuEnvState &emuenv, const AppEntry &app) {
    auto &state = emuenv.app.apps_list;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto it = std::ranges::find_if(state.apps, [&](const AppEntry &entry) {
            return entry.path == app.path;
        });
        if (it == state.apps.end())
            state.apps.push_back(app);
        else
            *it = app;
    }
    save_apps_cache(emuenv);
}

// The first of time.xml.corrupted, time.xml.1.corrupted, ... that does not exist, so an earlier copy is never replaced
static fs::path get_unused_corrupted_path(const fs::path &time_path, std::error_code &error) {
    for (int i = 0; i < 64; i++) {
        fs::path candidate{ time_path };
        candidate += i == 0 ? std::string(".corrupted") : fmt::format(".{}.corrupted", i);
        if (!fs::exists(candidate, error) && !error)
            return candidate;
        if (error)
            return {};
    }
    error = std::make_error_code(std::errc::file_exists);
    return {};
}

// The caller holds state.mutex. Returns false when time.xml exists but could neither be read nor moved
// aside: replacing it then would lose the records it holds, so the caller must not save. The records in
// memory are replaced only when this returns true, so a read that fails leaves them as they were.
static bool read_app_times(EmuEnvState &emuenv, AppsListState &state) {
    const auto time_path{ get_app_times_path(emuenv) };
    std::error_code error;
    const bool exists = fs::exists(time_path, error);
    if (error) {
        LOG_ERROR("Failed to inspect {}: {}", time_path, error.message());
        return false;
    }
    if (!exists) {
        state.app_times.clear();
        return true;
    }

    pugi::xml_document doc;
    const auto result = doc.load_file(time_path.c_str());
    if (!result) {
        // The file is there but could not be read this time, which says nothing about its content
        if (result.status == pugi::status_file_not_found || result.status == pugi::status_io_error || result.status == pugi::status_out_of_memory) {
            LOG_ERROR("Failed to read {}: {}", time_path, result.description());
            return false;
        }

        // Moved aside rather than deleted, so the records it still holds can be recovered by hand
        const auto corrupted{ get_unused_corrupted_path(time_path, error) };
        if (!error)
            fs::rename(time_path, corrupted, error);
        if (error) {
            LOG_ERROR("time.xml is corrupted at {} and could not be moved aside, leaving it unchanged: {}", time_path, error.message());
            return false;
        }
        LOG_ERROR("time.xml is corrupted at {}; moved it to {}.", time_path, corrupted);
        state.app_times.clear();
        return true;
    }

    std::map<std::string, std::vector<AppTime>> app_times;
    for (const auto &user : doc.child("time").children("user")) {
        const std::string user_id = user.attribute("id").as_string();
        for (const auto &app : user) {
            AppTime t;
            t.app_path = app.text().as_string();
            t.last_time_used = app.attribute("last-time-used").as_llong();
            t.time_used = app.attribute("time-used").as_llong();
            app_times[user_id].push_back(t);
        }
    }
    state.app_times = std::move(app_times);
    return true;
}

void load_app_times(EmuEnvState &emuenv) {
    auto &state = emuenv.app.apps_list;
    std::lock_guard<std::mutex> lock(state.mutex);
    read_app_times(emuenv, state);
}

// The caller holds state.mutex. Writes the records in memory, so any change to them first reads
// time.xml again: what memory holds may predate another instance's write or never have been loaded.
static bool save_app_times(EmuEnvState &emuenv) {
    auto &state = emuenv.app.apps_list;

    pugi::xml_document doc;
    auto decl = doc.append_child(pugi::node_declaration);
    decl.append_attribute("version") = "1.0";
    decl.append_attribute("encoding") = "utf-8";

    auto time_child = doc.append_child("time");

    for (auto &[user_id, app_times] : state.app_times) {
        std::ranges::sort(app_times, [](const AppTime &a, const AppTime &b) {
            return a.last_time_used > b.last_time_used;
        });

        auto user_child = time_child.append_child("user");
        user_child.append_attribute("id") = user_id.c_str();

        for (const auto &t : app_times) {
            auto app_child = user_child.append_child("app");
            app_child.append_attribute("last-time-used") = t.last_time_used;
            app_child.append_attribute("time-used") = t.time_used;
            app_child.append_child(pugi::node_pcdata).set_value(t.app_path.c_str());
        }
    }

    // Written next to the file then renamed over it, so an interrupted write never leaves a truncated time.xml.
    // The temporary name is random so that instances sharing the Vita FS never write to or remove each other's.
    const auto time_path{ get_app_times_path(emuenv) };
    std::random_device random;
    fs::path temporary{ time_path };
    temporary += fmt::format(".{:08x}{:08x}.tmp", random(), random());
    {
        // Without trunc: libstdc++ can't open a file with binary, trunc and noreplace together
        auto mode = std::ios::binary;
#ifdef __cpp_lib_ios_noreplace
        mode |= std::ios::noreplace;
#endif
        std::ofstream out(temporary, mode);
        if (!out.is_open()) {
            LOG_ERROR("Failed to create {}", temporary);
            return false;
        }
        doc.save(out);
        out.close();
        if (out.fail()) {
            LOG_ERROR("Failed to write {}", temporary);
            std::error_code error;
            fs::remove(temporary, error);
            return false;
        }
    }

    std::error_code error;
    fs::rename(temporary, time_path, error);
    if (error) {
        LOG_ERROR("Failed to replace {}: {}", time_path, error.message());
        fs::remove(temporary, error);
        return false;
    }
    return true;
}

void update_last_time_app_used(EmuEnvState &emuenv, const std::string &app_path) {
    auto &state = emuenv.app.apps_list;
    std::lock_guard<std::mutex> lock(state.mutex);

    // Kept apart from the records, so the time played is measured even when time.xml can't be read now
    const auto now = std::time(nullptr);
    state.session_starts[app_path] = now;

    if (!read_app_times(emuenv, state))
        return;

    const std::string &user_id = emuenv.io.user_id;
    auto it = find_app_time(state, user_id, app_path);

    if (it != state.app_times[user_id].end()) {
        it->last_time_used = now;
    } else {
        state.app_times[user_id].push_back({ app_path, now, 0 });
    }

    save_app_times(emuenv);
}

void continue_app_session(EmuEnvState &emuenv, const std::string &app_path) {
    auto &state = emuenv.app.apps_list;
    std::lock_guard<std::mutex> lock(state.mutex);

    // A launch that doesn't update the last time used (a LoadExec relaunch, or the live area of this app
    // being open) continues the session already counted. One that has no session yet starts it now.
    state.session_starts.try_emplace(app_path, std::time(nullptr));
}

void update_app_time_used(EmuEnvState &emuenv, const std::string &app_path) {
    auto &state = emuenv.app.apps_list;
    std::lock_guard<std::mutex> lock(state.mutex);

    const auto session_start = state.session_starts.find(app_path);
    if (session_start == state.session_starts.end()) {
        LOG_WARN("No launch time for '{}'; skipping.", app_path);
        return;
    }

    // Left as it is when the records can't be read, so the next stop counts this time too
    if (!read_app_times(emuenv, state))
        return;

    const auto now = std::time(nullptr);
    const int64_t session_time = now > session_start->second ? now - session_start->second : 0;

    const std::string &user_id = emuenv.io.user_id;
    auto it = find_app_time(state, user_id, app_path);
    if (it != state.app_times[user_id].end()) {
        it->time_used += session_time;
        it->last_time_used = now;
    } else {
        state.app_times[user_id].push_back({ app_path, now, session_time });
    }

    // A relaunch through LoadExec records no new launch time, so it counts on from here. Only once the
    // time is saved, otherwise it would be lost the next time the records are read.
    if (save_app_times(emuenv))
        session_start->second = now;
}

bool reset_last_time_app_used(EmuEnvState &emuenv, const std::string &app_path) {
    auto &state = emuenv.app.apps_list;
    std::lock_guard<std::mutex> lock(state.mutex);

    if (!read_app_times(emuenv, state))
        return false;

    const std::string &user_id = emuenv.io.user_id;
    auto it = find_app_time(state, user_id, app_path);

    if (it != state.app_times[user_id].end())
        it->last_time_used = 0;
    else
        state.app_times[user_id].push_back({ app_path, 0, 0 });

    return save_app_times(emuenv);
}

bool delete_app(EmuEnvState &emuenv, const std::string &app_path, const bool keep_savedata) {
    AppEntry app_entry;
    {
        auto &state = emuenv.app.apps_list;
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto it = std::ranges::find_if(state.apps,
            [&](const AppEntry &app) { return app.path == app_path; });
        if (it == state.apps.end()) {
            LOG_WARN("'{}' not found in apps list.", app_path);
            return false;
        }
        app_entry = *it;
    }

    const bool addcont_id_valid = is_safe_app_data_id(app_entry.addcont);
    const bool savedata_id_valid = is_safe_app_data_id(app_entry.savedata);
    const auto addcont_id{ safe_app_data_id(app_entry.addcont, app_path) };
    const auto savedata_id{ safe_app_data_id(app_entry.savedata, app_path) };
    const auto title_id{ safe_app_data_id(app_entry.title_id, app_path) };
    const auto shared_data{ find_shared_app_data(emuenv, app_path, addcont_id, savedata_id) };
    if (!shared_data.verified)
        LOG_WARN("Keeping addcont and savedata for '{}' because ownership could not be verified.", app_path);

    try {
        // The guest can leave read only directories under ux0, so those trees go through remove_tree
        fs_utils::remove_tree(emuenv.vita_fs_path / "ux0/app" / app_path);

        const auto custom_cfg{ emuenv.config_path / "config" / fmt::format("config_{}.xml", app_path) };
        if (fs::exists(custom_cfg))
            fs::remove_all(custom_cfg);

        const auto addcont{ emuenv.vita_fs_path / "ux0/addcont" / addcont_id };
        if (shared_data.verified && addcont_id_valid && !shared_data.addcont && fs::exists(addcont))
            fs_utils::remove_tree(addcont);
        else if (!addcont_id_valid)
            LOG_WARN("Keeping addcont because '{}' contains an invalid app-data ID.", app_path);
        else if (shared_data.addcont)
            LOG_WARN("Keeping addcont '{}' because another installed app uses it.", addcont_id);

        const auto license{ emuenv.vita_fs_path / "ux0/license" / title_id };
        if (fs::exists(license))
            fs_utils::remove_tree(license);

        const auto patch{ emuenv.vita_fs_path / "ux0/patch" / title_id };
        if (fs::exists(patch))
            fs_utils::remove_tree(patch);

        const auto savedata{ emuenv.vita_fs_path / "ux0/user" / emuenv.io.user_id / "savedata" / savedata_id };
        if (keep_savedata)
            LOG_INFO("Keeping savedata '{}' as requested.", savedata_id);
        else if (shared_data.verified && savedata_id_valid && !shared_data.savedata && fs::exists(savedata))
            fs_utils::remove_tree(savedata);
        else if (!savedata_id_valid)
            LOG_WARN("Keeping savedata because '{}' contains an invalid app-data ID.", app_path);
        else if (shared_data.savedata)
            LOG_WARN("Keeping savedata '{}' because another installed app uses it.", savedata_id);

        const auto shader_cache{ emuenv.cache_path / "shaders" / title_id };
        if (fs::exists(shader_cache))
            fs::remove_all(shader_cache);

        const auto shader_log{ emuenv.cache_path / "shaderlog" / title_id };
        if (fs::exists(shader_log))
            fs::remove_all(shader_log);

        const auto shader_log2{ emuenv.log_path / "shaderlog" / title_id };
        if (fs::exists(shader_log2))
            fs::remove_all(shader_log2);

        const auto export_tex{ emuenv.shared_path / "textures/export" / title_id };
        if (fs::exists(export_tex))
            fs::remove_all(export_tex);

        const auto import_tex{ emuenv.shared_path / "textures/import" / title_id };
        if (fs::exists(import_tex))
            fs::remove_all(import_tex);

        LOG_INFO("App successfully deleted '{}' [{}].", app_entry.title_id, app_entry.title);
    } catch (const std::exception &e) {
        LOG_ERROR("Failed to delete '{}' [{}]: {}", app_entry.title_id, app_entry.title, e.what());
        return false;
    }

    {
        auto &state = emuenv.app.apps_list;
        std::lock_guard<std::mutex> lock(state.mutex);

        std::erase_if(state.apps, [&](const AppEntry &app) { return app.path == app_path; });

        if (read_app_times(emuenv, state)) {
            for (auto &[user_id, times] : state.app_times) {
                std::erase_if(times, [&](const AppTime &t) { return t.app_path == app_path; });
            }

            save_app_times(emuenv);
        }
    }

    save_apps_cache(emuenv);
    return true;
}

std::vector<AppEntry> get_apps(const EmuEnvState &emuenv) {
    const auto &state = emuenv.app.apps_list;
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.apps;
}

std::optional<AppEntry> get_app(const EmuEnvState &emuenv, const std::string &app_path) {
    const auto &state = emuenv.app.apps_list;
    std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = std::ranges::find_if(state.apps, [&](const AppEntry &app) {
        return app.path == app_path;
    });
    if (it == state.apps.end())
        return std::nullopt;
    return *it;
}

void sort_apps(EmuEnvState &emuenv, const std::function<bool(const AppEntry &, const AppEntry &)> &compare) {
    auto &state = emuenv.app.apps_list;
    std::lock_guard<std::mutex> lock(state.mutex);
    std::sort(state.apps.begin(), state.apps.end(), compare);
}

std::map<std::string, AppTime> get_user_app_times(const EmuEnvState &emuenv) {
    const auto &state = emuenv.app.apps_list;
    std::lock_guard<std::mutex> lock(state.mutex);
    std::map<std::string, AppTime> result;
    const auto it = state.app_times.find(emuenv.io.user_id);
    if (it != state.app_times.end()) {
        for (const auto &t : it->second)
            result[t.app_path] = t;
    }
    return result;
}

bool set_app_info(EmuEnvState &emuenv, const std::string &app_path) {
    const auto &state = emuenv.app.apps_list;
    std::lock_guard<std::mutex> lock(state.mutex);

    const auto it = std::ranges::find_if(state.apps, [&](const AppEntry &app) { return app.path == app_path; });

    if (it == state.apps.end()) {
        LOG_ERROR("{} not found in apps list.", app_path);
        return false;
    }

    emuenv.io.app_path = it->path;
    emuenv.io.title_id = it->title_id;
    emuenv.io.addcont = it->addcont;
    emuenv.io.content_id = it->content_id;
    emuenv.io.savedata = it->savedata;
    emuenv.current_app_title = it->title;
    emuenv.app_info.app_version = it->app_ver;
    emuenv.app_info.app_category = it->category;
    emuenv.app_info.app_short_title = it->stitle;

    return true;
}

} // namespace app

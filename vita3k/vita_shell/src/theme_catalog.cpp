// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.

#include <vita_shell/functions.h>

#include <packages/sfo.h>

#include <util/fs.h>
#include <util/log.h>
#include <util/safe_time.h>
#include <util/string_utils.h>
#include <util/system.h>

#include <pugixml.hpp>

#include <algorithm>
#include <ctime>
#include <set>
#include <system_error>
#include <vector>

namespace vita_shell {

struct ThemeStamp {
    std::time_t updated;
    bool custom;
    bool operator==(const ThemeStamp &) const = default;
};

using ThemeStamps = std::map<std::string, ThemeStamp>;

static std::string theme_id_from_directory_id(const std::string &directory_id, bool custom) {
    if (custom)
        return directory_id;
    if (directory_id.size() == 29 && directory_id[9] == '_' && directory_id[12] == '-')
        return directory_id.substr(0, 9) + "-" + directory_id.substr(13);
    return directory_id;
}

static std::optional<std::time_t> theme_directory_timestamp(const fs::path &path) {
    std::error_code error;
    const auto time = fs::last_write_time(path, error);
    if (error) {
        LOG_ERROR("Cannot inspect theme '{}': {}", path, error.message());
        return std::nullopt;
    }
    return fs_utils::to_time_t(time);
}

static std::optional<ThemeStamps> theme_stamps(const fs::path &root) {
    ThemeStamps stamps;
    const auto themes = root / "ux0/theme";
    std::error_code error;
    const auto add_theme_stamp = [&](const fs::path &path, const bool custom) {
        const std::string folder = fs_utils::path_to_utf8(path.filename());
        const auto timestamp = theme_directory_timestamp(path);
        if (!timestamp)
            return false;
        const auto [stamp, inserted] = stamps.emplace(folder, ThemeStamp{ *timestamp, custom });
        if (!inserted && custom && !stamp->second.custom)
            stamp->second = { *timestamp, true };
        return true;
    };

    error.clear();
    fs::directory_iterator it(themes, error), end;
    if (error && error != std::errc::no_such_file_or_directory) {
        LOG_ERROR("Cannot enumerate themes '{}': {}", themes, error.message());
        return std::nullopt;
    }
    while (!error && it != end) {
        if (it->is_directory(error) && it->path().filename() != "custom_theme") {
            const auto path = it->path();
            if (!add_theme_stamp(path, false))
                return std::nullopt;
        }
        if (!error)
            it.increment(error);
    }
    if (error && error != std::errc::no_such_file_or_directory) {
        LOG_ERROR("Cannot enumerate themes '{}': {}", themes, error.message());
        return std::nullopt;
    }

    for (const auto &custom_themes : { themes.parent_path() / "custom_theme", themes / "custom_theme" }) {
        error.clear();
        if (fs::is_regular_file(custom_themes / "theme.xml", error) && !error
            && !add_theme_stamp(custom_themes, true))
            return std::nullopt;
        if (error && error != std::errc::no_such_file_or_directory && error != std::errc::not_a_directory) {
            LOG_ERROR("Cannot inspect custom theme metadata '{}': {}", custom_themes / "theme.xml", error.message());
            return std::nullopt;
        }
        error.clear();
        for (fs::directory_iterator custom(custom_themes, error), custom_end; !error && custom != custom_end; custom.increment(error)) {
            if (custom->is_directory(error) && !add_theme_stamp(custom->path(), true))
                return std::nullopt;
        }
        if (error && error != std::errc::no_such_file_or_directory && error != std::errc::not_a_directory) {
            LOG_ERROR("Cannot enumerate custom themes '{}': {}", custom_themes, error.message());
            return std::nullopt;
        }
    }
    return stamps;
}

static std::string cache_directory_id(const fs::path &directory) {
    return fs_utils::path_to_utf8(directory.filename());
}

static std::optional<std::string> vita_theme_path(const fs::path &vita_fs_path, const fs::path &directory) {
    const auto normalized_directory = directory.lexically_normal();
    const auto make_vita_path = [&](const fs::path &base, const std::string_view prefix) -> std::optional<std::string> {
        const auto relative = normalized_directory.lexically_relative(base.lexically_normal());
        if (relative.empty() || relative.is_absolute())
            return std::nullopt;
        std::string result(prefix);
        for (const auto &component : relative) {
            if (component == ".")
                continue;
            if (component == "..")
                return std::nullopt;
            result.push_back('/');
            result += fs_utils::path_to_utf8(component);
        }
        return result;
    };

    if (const auto custom = make_vita_path(vita_fs_path / "ux0/custom_theme", "ux0:custom_theme"))
        return custom;
    return make_vita_path(vita_fs_path / "ux0/theme", "ux0:theme");
}

static std::optional<fs::path> host_theme_path(const fs::path &vita_fs_path, const std::string &vita_path) {
    constexpr std::string_view custom_prefix = "ux0:custom_theme";
    constexpr std::string_view theme_prefix = "ux0:theme/";
    std::string_view relative;
    fs::path base;
    if (vita_path == custom_prefix) {
        base = vita_fs_path / "ux0/custom_theme";
    } else if (vita_path.starts_with("ux0:custom_theme/")) {
        base = vita_fs_path / "ux0/custom_theme";
        relative = std::string_view(vita_path).substr(custom_prefix.size() + 1);
    } else if (vita_path.starts_with(theme_prefix)) {
        base = vita_fs_path / "ux0/theme";
        relative = std::string_view(vita_path).substr(theme_prefix.size());
    } else {
        return std::nullopt;
    }

    const auto relative_path = fs_utils::utf8_to_path(std::string(relative));
    if (relative_path.has_root_path())
        return std::nullopt;
    for (const auto &component : relative_path)
        if (component.empty() || component == "." || component == "..")
            return std::nullopt;
    return (base / relative_path).lexically_normal();
}

static bool load_cache(const fs::path &path, const fs::path &vita_fs_path, int language, const ThemeStamps &stamps, ThemeCatalog &catalog) {
    if (!fs::exists(path))
        return false;
    pugi::xml_document doc;
    const auto result = doc.load_file(path.c_str());
    const auto root = doc.child("themes");

    std::set<std::string> expected_ids;
    for (const auto &[directory_id, stamp] : stamps) {
        expected_ids.insert(theme_id_from_directory_id(directory_id, stamp.custom));
    }
    if (!result || !root || root.attribute("version").as_uint() != 2
        || root.attribute("language").as_int(-1) != language) {
        LOG_WARN("Theme cache '{}' is invalid or outdated; rebuilding.", path);
        return false;
    }

    ThemeCatalog loaded;
    std::set<std::string> cached_ids;
    for (const auto &node : root.children("theme")) {
        const std::string id = node.attribute("id").as_string();
        const std::string cached_vita_path = node.attribute("path").as_string();
        ThemeInfo theme;
        const auto updated = static_cast<std::time_t>(node.attribute("updated").as_llong());
        if (id.empty() || !node.attribute("path") || !node.attribute("title")
            || !node.attribute("provider") || !node.attribute("version") || !node.attribute("size")
            || !node.attribute("updated") || !node.attribute("package") || !node.attribute("home") || !node.attribute("lock")) {
            LOG_WARN("Theme cache '{}' contains an invalid entry; rebuilding.", path);
            return false;
        }
        theme.title = node.attribute("title").as_string();
        theme.provided = node.attribute("provider").as_string();
        theme.version = node.attribute("version").as_string();
        theme.size = static_cast<size_t>(node.attribute("size").as_ullong());
        theme.preview[ThemeImage::Package] = node.attribute("package").as_string();
        theme.preview[ThemeImage::Home] = node.attribute("home").as_string();
        theme.preview[ThemeImage::Lock] = node.attribute("lock").as_string();

        const auto cached_directory = host_theme_path(vita_fs_path, cached_vita_path).value_or(fs::path{});
        const auto directory_id = cache_directory_id(cached_directory);
        const auto current_stamp = stamps.find(directory_id);
        if (id.empty() || cached_directory.empty() || !expected_ids.contains(id) || loaded.info.contains(id)
            || current_stamp == stamps.end() || current_stamp->second.updated != updated
            || theme_id_from_directory_id(directory_id, current_stamp->second.custom) != id || !cached_ids.insert(directory_id).second) {
            LOG_WARN("Theme cache metadata does not match installed theme '{}'; rebuilding.", id);
            return false;
        }
        const auto expected_directory = find_installed_theme_directory(vita_fs_path, directory_id);
        if (!expected_directory || cached_directory.lexically_normal() != expected_directory->lexically_normal()) {
            LOG_WARN("Theme cache metadata does not match installed theme '{}'; rebuilding.", id);
            return false;
        }

        theme.installed_path = cached_directory;
        SAFE_LOCALTIME(&updated, &theme.updated);
        loaded.info.emplace(id, std::move(theme));
        loaded.list.emplace_back(id, updated);
    }
    if (loaded.info.size() != expected_ids.size())
        return false;

    catalog = std::move(loaded);
    return true;
}

static void save_cache(const fs::path &path, const fs::path &vita_fs_path, int language, const ThemeStamps &stamps, const ThemeCatalog &catalog) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    if (error) {
        LOG_ERROR("Cannot create theme cache directory '{}': {}", path.parent_path(), error.message());
        return;
    }

    const auto count = static_cast<size_t>(std::count_if(catalog.list.begin(), catalog.list.end(), [](const auto &entry) {
        return entry.first != "default";
    }));
    std::set<std::string> expected_ids;
    for (const auto &[directory_id, stamp] : stamps) {
        expected_ids.insert(theme_id_from_directory_id(directory_id, stamp.custom));
    }
    if (count != expected_ids.size()) {
        LOG_WARN("Theme cache was not written because the catalog is incomplete.");
        return;
    }
    pugi::xml_document doc;
    auto root = doc.append_child("themes");
    root.append_attribute("version") = 2;
    root.append_attribute("language") = language;
    for (const auto &[id, updated] : catalog.list) {
        if (id == "default")
            continue;
        const auto &theme = catalog.info.at(id);
        const auto directory_id = cache_directory_id(theme.installed_path);
        const auto stamp = stamps.find(directory_id);
        const auto path_in_vita = vita_theme_path(vita_fs_path, theme.installed_path);
        if (theme.installed_path.empty() || !path_in_vita || stamp == stamps.end() || stamp->second.updated != updated) {
            LOG_ERROR("Cannot write cache entry for theme '{}' at '{}'.", id, path_in_vita.value_or(""));
            return;
        }
        auto node = root.append_child("theme");
        node.append_attribute("id") = id.c_str();
        node.append_attribute("path") = path_in_vita->c_str();
        node.append_attribute("title") = theme.title.c_str();
        node.append_attribute("provider") = theme.provided.c_str();
        node.append_attribute("version") = theme.version.c_str();
        node.append_attribute("size") = static_cast<unsigned long long>(theme.size);
        node.append_attribute("updated") = static_cast<long long>(updated);
        node.append_attribute("package") = theme.preview.contains(ThemeImage::Package) ? theme.preview.at(ThemeImage::Package).c_str() : "";
        node.append_attribute("home") = theme.preview.contains(ThemeImage::Home) ? theme.preview.at(ThemeImage::Home).c_str() : "";
        node.append_attribute("lock") = theme.preview.contains(ThemeImage::Lock) ? theme.preview.at(ThemeImage::Lock).c_str() : "";
    }
    const auto temporary = path.parent_path() / "themes.xml.tmp";
    const auto backup = path.parent_path() / "themes.xml.bak";
    if (!doc.save_file(temporary.c_str())) {
        LOG_ERROR("Cannot write theme cache '{}'.", temporary);
        return;
    }

    const bool had_cache = fs::exists(path);
    if (had_cache) {
        fs::remove(backup, error);
        if (!error)
            fs::rename(path, backup, error);
    }
    if (!error)
        fs::rename(temporary, path, error);
    if (error) {
        LOG_ERROR("Cannot replace theme cache '{}': {}", path, error.message());
        if (had_cache && fs::exists(backup) && !fs::exists(path)) {
            std::error_code restore_error;
            fs::rename(backup, path, restore_error);
            if (restore_error)
                LOG_ERROR("Cannot restore theme cache '{}': {}", path, restore_error.message());
        }
        return;
    }
    if (had_cache) {
        fs::remove(backup, error);
        if (error)
            LOG_WARN("Cannot remove theme cache backup '{}': {}", backup, error.message());
    }
}

static const char *locale(int language) {
    switch (language) {
    case SCE_SYSTEM_PARAM_LANG_JAPANESE: return "m_ja";
    case SCE_SYSTEM_PARAM_LANG_ENGLISH_US: return "m_en";
    case SCE_SYSTEM_PARAM_LANG_FRENCH: return "m_fr";
    case SCE_SYSTEM_PARAM_LANG_SPANISH: return "m_es";
    case SCE_SYSTEM_PARAM_LANG_GERMAN: return "m_de";
    case SCE_SYSTEM_PARAM_LANG_ITALIAN: return "m_it";
    case SCE_SYSTEM_PARAM_LANG_DUTCH: return "m_nl";
    case SCE_SYSTEM_PARAM_LANG_PORTUGUESE_PT: return "m_pt";
    case SCE_SYSTEM_PARAM_LANG_RUSSIAN: return "m_ru";
    case SCE_SYSTEM_PARAM_LANG_KOREAN: return "m_ko";
    case SCE_SYSTEM_PARAM_LANG_CHINESE_T: return "m_ch";
    case SCE_SYSTEM_PARAM_LANG_CHINESE_S: return "m_zh";
    case SCE_SYSTEM_PARAM_LANG_FINNISH: return "m_fi";
    case SCE_SYSTEM_PARAM_LANG_SWEDISH: return "m_sv";
    case SCE_SYSTEM_PARAM_LANG_DANISH: return "m_da";
    case SCE_SYSTEM_PARAM_LANG_NORWEGIAN: return "m_no";
    case SCE_SYSTEM_PARAM_LANG_POLISH: return "m_pl";
    case SCE_SYSTEM_PARAM_LANG_PORTUGUESE_BR: return "m_pt-br";
    case SCE_SYSTEM_PARAM_LANG_ENGLISH_GB: return "m_en-gb";
    case SCE_SYSTEM_PARAM_LANG_TURKISH: return "m_tr";
    default: return "";
    }
}

static void add_default_theme(const fs::path &root, const std::string &default_title, ThemeCatalog &catalog) {
    const auto firmware = root / "vs0/data/internal/theme";
    std::error_code error;
    if (!fs::is_directory(firmware, error)) {
        if (error && error != std::errc::no_such_file_or_directory)
            LOG_ERROR("Cannot inspect firmware theme '{}': {}", firmware, error.message());
        return;
    }
    if (fs::is_empty(firmware, error) || error) {
        if (error)
            LOG_ERROR("Cannot inspect firmware theme '{}': {}", firmware, error.message());
        return;
    }

    ThemeInfo theme;
    theme.installed_path = firmware;
    theme.title = default_title;
    theme.preview[ThemeImage::Package] = "data/internal/theme/theme_defaultImage.png";
    theme.preview[ThemeImage::Home] = "data/internal/theme/defaultTheme_homeScreen.png";
    theme.preview[ThemeImage::Lock] = "data/internal/theme/defaultTheme_startScreen.png";
    catalog.info.insert_or_assign("default", std::move(theme));
    catalog.list.emplace_back("default", std::time_t{});
}

std::optional<ThemeCatalog> build_theme_catalog(const fs::path &root, int language, const std::string &default_title, IOState &io) {
    ThemeCatalog catalog;
    const auto stamps = theme_stamps(root);
    if (!stamps)
        return std::nullopt;
    const auto cache = root / "ux0/temp/themes.xml";
    if (load_cache(cache, root, language, *stamps, catalog)) {
        add_default_theme(root, default_title, catalog);
        return catalog;
    }
    bool complete = true;
    for (const auto &[id, stamp] : *stamps) {
        const auto updated = stamp.updated;
        const auto theme_id = theme_id_from_directory_id(id, stamp.custom);
        if (catalog.info.contains(theme_id))
            continue;
        const auto directory = find_installed_theme_directory(root, id);
        if (!directory) {
            LOG_ERROR("Cannot locate installed theme '{}'", id);
            complete = false;
            continue;
        }
        ThemeReader reader(*directory, root, true, &io);
        std::vector<uint8_t> xml;
        pugi::xml_document doc;
        if (!reader.read("theme.xml", xml) || !doc.load_buffer(xml.data(), xml.size()) || !doc.child("theme").child("InfomationProperty")) {
            LOG_ERROR("Cannot read theme metadata for '{}'.", id);
            complete = false;
            continue;
        }
        const auto info = doc.child("theme").child("InfomationProperty");
        ThemeInfo theme;
        theme.installed_path = *directory;
        theme.preview[ThemeImage::Package] = info.child("m_packageImageFilePath").text().as_string();
        theme.preview[ThemeImage::Home] = info.child("m_homePreviewFilePath").text().as_string();
        theme.preview[ThemeImage::Lock] = info.child("m_startPreviewFilePath").text().as_string();
        const auto localized = [language](const pugi::xml_node &node) {
            const auto value = node.child("m_param").child(locale(language)).text();
            return std::string(value.empty() ? node.child("m_default").text().as_string() : value.as_string());
        };
        theme.title = localized(info.child("m_title"));
        theme.provided = localized(info.child("m_provider"));
        theme.version = info.child("m_contentVer").text().as_string();
        std::uintmax_t size = 0;
        for (const auto &entry : fs::recursive_directory_iterator(*directory))
            if (entry.is_regular_file())
                size += entry.file_size();
        theme.size = static_cast<size_t>(size / 1024);
        SAFE_LOCALTIME(&updated, &theme.updated);
        catalog.info.emplace(theme_id, std::move(theme));
        catalog.list.emplace_back(theme_id, updated);
    }
    std::sort(catalog.list.begin(), catalog.list.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    const auto current_stamps = complete ? theme_stamps(root) : std::nullopt;
    if (complete && !current_stamps)
        return std::nullopt;
    if (complete && stamps == current_stamps)
        save_cache(cache, root, language, *stamps, catalog);
    else if (!complete)
        LOG_WARN("Theme cache was not replaced because some themes could not be read.");
    add_default_theme(root, default_title, catalog);
    return catalog;
}
} // namespace vita_shell

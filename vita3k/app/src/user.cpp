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
#include <config/functions.h>
#include <config/state.h>
#include <emuenv/state.h>
#include <io/state.h>
#include <np/fake_auth.h>
#include <regmgr/functions.h>
#include <util/fs.h>
#include <util/log.h>

#include <array>

#include <pugixml.hpp>

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_filesystem.h>

#include <fmt/format.h>

namespace app {

namespace {

static std::string next_free_id(const std::map<std::string, User> &users) {
    int id = 0;
    for (const auto &[key, _] : users) {
        int val = 0;
        try {
            val = std::stoi(key);
        } catch (...) {
            continue;
        }
        if (id != val)
            break;
        ++id;
    }
    return fmt::format("{:0>2d}", id);
}

// Keep profile identity serialization here; registry access uses the shared API.
static bool sync_profile_account_id(RegMgrState &regmgr, uint64_t account_id) {
    std::array<uint8_t, sizeof(account_id)> current{};
    if (regmgr::get_bin_value(regmgr, "/CONFIG/NP/", "account_id", current.data(), current.size()) != current.size())
        return false;

    std::array<uint8_t, sizeof(account_id)> bytes{};
    for (size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<uint8_t>(account_id >> (8 * i));
    if (bytes != current)
        regmgr::set_bin_value(regmgr, "/CONFIG/NP/", "account_id", bytes.data(), bytes.size());
    return true;
}

} // namespace

void load_users(EmuEnvState &emuenv) {
    auto &user_list = emuenv.app.user_list;
    user_list.users.clear();

    const auto user_path = emuenv.vita_fs_path / "ux0/user";
    if (!fs::exists(user_path) || fs::is_empty(user_path))
        return;

    for (const auto &path : fs::directory_iterator(user_path)) {
        if (!fs::is_directory(path))
            continue;

        pugi::xml_document user_xml;
        if (!user_xml.load_file((path.path() / "user.xml").c_str()))
            continue;

        const auto user_child = user_xml.child("user");

        std::string user_id;
        if (!user_child.attribute("id").empty())
            user_id = user_child.attribute("id").as_string();
        else
            user_id = path.path().stem().string();

        auto &user = user_list.users[user_id];
        user.id = user_id;
        user.profile_uuid = user_child.attribute("profile-uuid").as_string();
        if (!user_child.attribute("name").empty())
            user.name = user_child.attribute("name").as_string();

        auto theme = user_child.child("theme");
        if (!theme.attribute("use-background").empty())
            user.use_theme_bg = theme.attribute("use-background").as_bool();

        if (!theme.child("content-id").text().empty())
            user.theme_id = theme.child("content-id").text().as_string();

        auto start = user_child.child("start-screen");
        if (!start.attribute("type").empty())
            user.start_type = start.attribute("type").as_string();

        if (!start.child("path").text().empty())
            user.start_path = start.child("path").text().as_string();

        for (const auto &bg : user_child.child("backgrounds"))
            user.backgrounds.emplace_back(bg.text().as_string());

        // Migrate old profiles once. Never replace a present but invalid identity.
        if (user_child.attribute("profile-uuid").empty()) {
            const auto uuid = np::generate_profile_uuid();
            if (uuid) {
                user.profile_uuid = *uuid;
                if (!save_user(emuenv, user_id))
                    user.profile_uuid.clear(); // Do not use an identity that was not saved.
            }
        } else if (!np::valid_profile_uuid(user.profile_uuid)) {
            LOG_ERROR("Invalid profile UUID for user {}", user_id);
        }
    }
}

bool save_user(EmuEnvState &emuenv, const std::string &user_id) {
    const auto &user_list = emuenv.app.user_list;
    const auto it = user_list.users.find(user_id);
    if (it == user_list.users.end()) {
        LOG_ERROR("Cannot save unknown user id: {}", user_id);
        return false;
    }

    const auto user_path = emuenv.vita_fs_path / "ux0/user" / user_id;
    std::error_code error;
    fs::create_directories(user_path, error);
    if (error) {
        LOG_ERROR("Cannot create user directory {}: {}", user_path, error.message());
        return false;
    }

    const auto &user = it->second;

    pugi::xml_document user_xml;
    auto declaration = user_xml.append_child(pugi::node_declaration);
    declaration.append_attribute("version") = "1.0";
    declaration.append_attribute("encoding") = "utf-8";

    auto user_child = user_xml.append_child("user");
    user_child.append_attribute("id") = user.id.c_str();
    user_child.append_attribute("name") = user.name.c_str();
    if (!user.profile_uuid.empty())
        user_child.append_attribute("profile-uuid") = user.profile_uuid.c_str();

    auto theme = user_child.append_child("theme");
    theme.append_attribute("use-background") = user.use_theme_bg;
    theme.append_child("content-id").append_child(pugi::node_pcdata).set_value(user.theme_id.c_str());

    auto start_screen = user_child.append_child("start-screen");
    start_screen.append_attribute("type") = user.start_type.c_str();
    start_screen.append_child("path").append_child(pugi::node_pcdata).set_value(user.start_path.c_str());

    auto bg_path = user_child.append_child("backgrounds");
    for (const auto &bg : user.backgrounds)
        bg_path.append_child("background").append_child(pugi::node_pcdata).set_value(bg.c_str());

    const auto destination = user_path / "user.xml";
    const auto temporary = user_path / "user.xml.tmp";
    if (!user_xml.save_file(temporary.c_str())) {
        LOG_ERROR("Failed to save user {} in {}", user.id, temporary);
        fs::remove(temporary, error);
        return false;
    }
    // Replace only after a complete write, so migration cannot truncate the profile.
    if (!SDL_RenamePath(fs_utils::path_to_utf8(temporary).c_str(), fs_utils::path_to_utf8(destination).c_str())) {
        LOG_ERROR("Failed to replace user profile {}: {}", user.id, SDL_GetError());
        fs::remove(temporary, error);
        return false;
    }
    return true;
}

std::string create_user(EmuEnvState &emuenv, const std::string &name) {
    auto &user_list = emuenv.app.user_list;
    const std::string new_id = next_free_id(user_list.users);

    const auto uuid = np::generate_profile_uuid();
    User user;
    user.id = new_id;
    // Offline profiles remain usable if secure randomness is unavailable.
    if (uuid)
        user.profile_uuid = *uuid;
    user.name = name;
    user.theme_id = "default";
    user.use_theme_bg = true;
    user.start_type = "default";

    user_list.users[new_id] = std::move(user);
    if (!save_user(emuenv, new_id)) {
        user_list.users.erase(new_id);
        return {};
    }

    return new_id;
}

bool delete_user(EmuEnvState &emuenv, const std::string &user_id) {
    auto &user_list = emuenv.app.user_list;

    // ux0 holds the user registration, so it goes last and a failure before it keeps the user
    for (const auto &user_path : { emuenv.vita_fs_path / "ur0/user" / user_id, emuenv.vita_fs_path / "ux0/user" / user_id }) {
        std::error_code error;
        fs_utils::remove_tree(user_path, error);
        if (error) {
            LOG_ERROR("Failed to remove {}: {}", user_path, error.message());
            return false;
        }
    }

    user_list.users.erase(user_id);

    if (emuenv.cfg.user_id == user_id) {
        emuenv.cfg.user_id.clear();
        config::serialize_config(emuenv.cfg, emuenv.cfg.config_path);
        emuenv.io.user_id.clear();
        emuenv.io.user_name.clear();
        sync_profile_account_id(emuenv.regmgr, 0);
    }
    return true;
}

bool activate_user(EmuEnvState &emuenv, const std::string &user_id) {
    const auto &user_list = emuenv.app.user_list;
    const auto it = user_list.users.find(user_id);
    if (it == user_list.users.end()) {
        LOG_ERROR("Cannot activate unknown user id: {}", user_id);
        return false;
    }

    // Also retries initialization after firmware installation or a storage change.
    const auto registry_path = emuenv.vita_fs_path / "vd0/registry/system.dreg";
    if (emuenv.regmgr.system_dreg_path != registry_path)
        regmgr::init_regmgr(emuenv.regmgr, emuenv.vita_fs_path);
    const auto account_id = np::profile_account_id(it->second.profile_uuid);
    if (!sync_profile_account_id(emuenv.regmgr, account_id.value_or(0)))
        LOG_WARN("Cannot synchronize the profile Account ID: registry field is missing or is not 8 bytes");

    emuenv.io.user_id = user_id;
    emuenv.io.user_name = it->second.name;
    return true;
}

} // namespace app
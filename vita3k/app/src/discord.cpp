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

#if USE_DISCORD

#include <app/discord.h>
#include <util/log.h>

#include <chrono>

struct DiscordState {
    std::unique_ptr<discord::Core> core;
    bool running = false;
};

namespace discordrpc {

DiscordState discord_state{};

bool init() {
    if (discord_state.running && discord_state.core) {
        return true;
    }

    discord::Core *core{};
    auto result = discord::Core::Create(570296795943403530, DiscordCreateFlags_NoRequireDiscord, &core);
    if (result != discord::Result::Ok) {
        // InternalError is what the SDK returns when the Discord client is not running, which is expected.
        if (result != discord::Result::InternalError)
            LOG_ERROR("Failed to initialize Discord Rich Presence, err_code: {}", static_cast<int>(result));
        return false;
    }
    discord_state.core.reset(core);
    if (!discord_state.core) {
        LOG_ERROR("Failed to instantiate discord core, err_code: {}", static_cast<int>(result));
        return false;
    }
    discord_state.running = true;
    return true;
}

bool is_running() {
    return discord_state.running && discord_state.core;
}

void run_callbacks() {
    if (is_running()) {
        const auto result = discord_state.core->RunCallbacks();
        if (result != discord::Result::Ok)
            shutdown();
    }
}

void clear_presence() {
    if (!is_running()) {
        return;
    }

    discord_state.core->ActivityManager().ClearActivity([](discord::Result result) {
        if (result != discord::Result::Ok) {
            LOG_ERROR("Error clearing Discord Rich Presence, err_code: {}", static_cast<int>(result));
        }
    });
}

void shutdown() {
    discord_state.running = false;
    discord_state.core.reset();
}

bool update_init_status(bool discord_rich_presence, bool *discord_rich_presence_old) {
    using clock = std::chrono::steady_clock;
    static constexpr auto retry_delay = std::chrono::seconds(5);
    static clock::time_point last_try{};

    if (!discord_rich_presence) {
        if (*discord_rich_presence_old) {
            clear_presence();
            shutdown();
        }
        *discord_rich_presence_old = false;
        return false;
    }

    bool connected = false;
    if (!is_running()) {
        // Discord may be opened after Vita3K, so keep trying at a low rate.
        const auto now = clock::now();
        if (!*discord_rich_presence_old || now - last_try >= retry_delay) {
            last_try = now;
            connected = init();
        }
    }
    *discord_rich_presence_old = true;

    run_callbacks();
    return connected;
}

void update_presence(const std::string &state, const std::string &details, bool reset_timer) {
    discord::Activity activity{};

    if (is_running()) {
        activity.SetDetails(details.c_str());
        activity.SetState(state.c_str());
        activity.GetAssets().SetLargeImage("vita3k-logo");
        activity.GetAssets().SetLargeText("Vita3K is the world's first functional PlayStation Vita emulator");
        activity.SetType(discord::ActivityType::Playing);
        if (reset_timer) {
            activity.GetTimestamps().SetStart(time(nullptr));
        }
        discord_state.core->ActivityManager().UpdateActivity(activity, [](discord::Result result) {
            if (result == discord::Result::TransactionAborted) {
                LOG_DEBUG("Discord Rich Presence update was cancelled before completion.");
            } else if (result != discord::Result::Ok) {
                LOG_ERROR("Error updating Discord Rich Presence, err_code: {}", static_cast<int>(result));
            }
        });
    }
}
} // namespace discordrpc
#endif

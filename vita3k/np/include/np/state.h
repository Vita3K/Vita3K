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

#include <np/common.h>
#include <np/fake_auth.h>
#include <np/trophy/context.h>

#include <mem/util.h> // Address.

#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

struct SceNpServiceStateCallback {
    Address pc;
    Address data;
};

using np_callbacks = std::map<int, SceNpServiceStateCallback>;

struct NpTrophyUnlockCallbackData {
    std::string np_com_id;
    std::string trophy_id;
    std::string trophy_name;
    std::string trophy_detail;
    np::trophy::SceNpTrophyGrade trophy_kind{};
    std::vector<std::uint8_t> icon_buf;
};

using NpTrophyUnlockCallback = std::function<void(NpTrophyUnlockCallbackData &)>;

struct NpTrophyState {
    bool inited = false;
    std::mutex access_mutex;

    std::vector<np::trophy::Context> contexts;
    std::mutex callback_mutex;
    std::vector<NpTrophyUnlockCallback> trophy_unlock_callbacks;

    void add_trophy_unlock_callback(NpTrophyUnlockCallback cb) {
        std::lock_guard lock(callback_mutex);
        trophy_unlock_callbacks.push_back(std::move(cb));
    }

    void clear_trophy_unlock_callbacks() {
        std::lock_guard lock(callback_mutex);
        trophy_unlock_callbacks.clear();
    }
};

enum SceNpServiceState : uint32_t {
    SCE_NP_SERVICE_STATE_UNKNOWN = 0,
    SCE_NP_SERVICE_STATE_SIGNED_OUT = 1,
    SCE_NP_SERVICE_STATE_SIGNED_IN = 2,
    SCE_NP_SERVICE_STATE_ONLINE = 3
};

struct NpTusRequest {
    SceInt32 title_context_id = 0;
    std::optional<SceInt32> result;
};

struct NpTusState {
    bool inited = false;
    std::mutex access_mutex;
    // Simulated handles and immediate TSS failures; no PSN authentication or storage.
    std::unordered_map<SceUID, bool> title_contexts;
    std::unordered_map<SceUID, NpTusRequest> requests;
};

struct NpAuthRequest {
    Address ticket_cb = 0;
    Address cb_arg = 0;
    bool pending = true;
    bool fake_authentication = false;
    std::optional<np::FakePsnTicket> ticket;
};

struct NpAuthState {
    std::mutex access_mutex;
    SceInt32 next_request_id = 1;
    std::map<SceInt32, NpAuthRequest> requests;
};

struct NpState {
    bool inited = false;
    np_callbacks cbs;
    SceUID state_cb_id;

    NpTrophyState trophy_state;
    NpTusState tus_state;
    NpAuthState auth_state;
    np::CommunicationID comm_id;
};

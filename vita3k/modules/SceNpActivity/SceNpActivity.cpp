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

#include <module/module.h>

#include <appmgr/functions.h>
#include <io/state.h>
#include <np/state.h>
#include <v3kn/account.h>
#include <v3kn/activity.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

static bool validate_app_version(uint32_t version) {
    return version == 0 || (version >= 100 && version <= 9999);
}

static bool validate_escaped_param(std::string_view param) {
    const auto is_hex = [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    };
    for (size_t i = 0; i < param.size(); ++i) {
        const auto c = static_cast<unsigned char>(param[i]);
        if (c <= 0x20 || c >= 0x7f)
            return false;
        if (c == '%') {
            if (param.size() - i < 3 || !is_hex(param[i + 1]) || !is_hex(param[i + 2]))
                return false;
            i += 2;
        }
    }
    return true;
}

enum SceNpActivityError : uint32_t {
    SCE_NP_ACTIVITY_ERROR_ALREADY_INITIALIZED = 0x80552301,
    SCE_NP_ACTIVITY_ERROR_NOT_INITIALIZED = 0x80552302,
    SCE_NP_ACTIVITY_ERROR_INVALID_ARGUMENT = 0x80552303,
    SCE_NP_ACTIVITY_ERROR_INVALID_URI_SCHEME = 0x80552304,
    SCE_NP_ACTIVITY_ERROR_INVALID_STATUS_MESSAGE = 0x80552305,
    SCE_NP_ACTIVITY_ERROR_SIGNOUT = 0x80552306,
    SCE_NP_ACTIVITY_ERROR_INVALID_APP_VER = 0x80552308,
    SCE_NP_ACTIVITY_ERROR_INVALID_APP_PARAM = 0x80552309,
};

struct SceNpActivityStatusMessage {
    char data[1025];
};

struct SceNpActivityStatusActionUri {
    char data[1025];
};

struct SceNpActivityStatusAppStartupParam {
    uint32_t app_version;
    char escaped_param[897];
    uint8_t reserved[3];
};

static bool get_message(const SceNpActivityStatusMessage &message, std::string_view &text) {
    const auto end = std::find(std::begin(message.data), std::end(message.data), '\0');
    if (end == std::end(message.data))
        return false;
    text = std::string_view(message.data, static_cast<size_t>(end - message.data));
    return true;
}

static uint32_t post_status_error(v3kn::NpActivityPostStatusResult result) {
    switch (result) {
    case v3kn::NpActivityPostStatusResult::valid:
        return 0;
    case v3kn::NpActivityPostStatusResult::empty_message:
        return SCE_NP_ACTIVITY_ERROR_INVALID_ARGUMENT;
    case v3kn::NpActivityPostStatusResult::invalid_message:
        return SCE_NP_ACTIVITY_ERROR_INVALID_STATUS_MESSAGE;
    case v3kn::NpActivityPostStatusResult::invalid_uri:
        return SCE_NP_ACTIVITY_ERROR_INVALID_URI_SCHEME;
    case v3kn::NpActivityPostStatusResult::signed_out:
        return SCE_NP_ACTIVITY_ERROR_SIGNOUT;
    }
    return SCE_NP_ACTIVITY_ERROR_INVALID_ARGUMENT;
}

EXPORT(int, sceNpActivityInit, void *option) {
    if (option)
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_INVALID_ARGUMENT);
    if (emuenv.np.activity_inited.exchange(true))
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_ALREADY_INITIALIZED);
    return 0;
}

EXPORT(int, sceNpActivityPostAppStartupStatus, const SceNpActivityStatusMessage *message, const SceNpActivityStatusAppStartupParam *param, void *option) {
    LOG_DEBUG("sceNpActivityPostAppStartupStatus: message_present={}, param_present={}, option_present={}", message != nullptr, param != nullptr, option != nullptr);
    if (!emuenv.np.activity_inited.load())
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_NOT_INITIALIZED);
    if (!message || !param || option)
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_INVALID_ARGUMENT);

    std::string_view text;
    if (!get_message(*message, text))
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_INVALID_STATUS_MESSAGE);
    const auto validation = v3kn::validate_np_activity_post_status(text, std::nullopt);
    if (validation == v3kn::NpActivityPostStatusResult::empty_message)
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_INVALID_ARGUMENT);
    if (validation != v3kn::NpActivityPostStatusResult::valid)
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_INVALID_STATUS_MESSAGE);
    LOG_DEBUG("sceNpActivityPostAppStartupStatus: message='{}', app_version={}", text, param->app_version);
    if (!validate_app_version(param->app_version))
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_INVALID_APP_VER);

    const auto end = std::find(std::begin(param->escaped_param), std::end(param->escaped_param), '\0');
    const std::string_view escaped_param(param->escaped_param, static_cast<size_t>(end - param->escaped_param));
    LOG_DEBUG("sceNpActivityPostAppStartupStatus: escaped_param='{}', terminated={}", escaped_param, end != std::end(param->escaped_param));
    if (end == std::end(param->escaped_param) || !validate_escaped_param(escaped_param))
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_INVALID_APP_PARAM);
    if (v3kn::get_v3kn_user_info(emuenv).online_id.empty())
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_SIGNOUT);

    return UNIMPLEMENTED();
}

EXPORT(int, sceNpActivityPostStatus, const SceNpActivityStatusMessage *message, const SceNpActivityStatusActionUri *action_uri, void *option) {
    if (!emuenv.np.activity_inited.load())
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_NOT_INITIALIZED);
    if (!message || option)
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_INVALID_ARGUMENT);

    std::string_view text;
    if (!get_message(*message, text))
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_INVALID_STATUS_MESSAGE);

    std::optional<std::string_view> uri;
    if (action_uri) {
        const auto uri_end = std::find(std::begin(action_uri->data), std::end(action_uri->data), '\0');
        if (uri_end == std::end(action_uri->data))
            return RET_ERROR(SCE_NP_ACTIVITY_ERROR_INVALID_URI_SCHEME);
        uri = std::string_view(action_uri->data, static_cast<size_t>(uri_end - action_uri->data));
    }

    const auto process = get_process_io_context(emuenv, thread_id, export_name);
    if (!process)
        return RET_ERROR(process.error());
    const uint32_t error = post_status_error(v3kn::post_np_activity_status(emuenv, *process->io, text, uri));
    return error ? RET_ERROR(error) : 0;
}

EXPORT(int, sceNpActivityTerm) {
    if (!emuenv.np.activity_inited.exchange(false))
        return RET_ERROR(SCE_NP_ACTIVITY_ERROR_NOT_INITIALIZED);
    return 0;
}

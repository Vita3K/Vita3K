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

#include <io/state.h>
#include <kernel/state.h>
#include <np/common.h>
#include <np/fake_auth.h>
#include <np/state.h>
#include <regmgr/functions.h>

#include <array>
#include <cstring>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceNpCommon);

enum SceNpUtilErrorCode {
    SCE_NP_UTIL_Ok = 0x0,
    SCE_NP_UTIL_ERROR_INVALID_ARGUMENT = 0x80550601,
    SCE_NP_UTIL_ERROR_INVALID_NP_ID = 0x80550605,
    SCE_NP_UTIL_ERROR_NOT_MATCH = 0x80550609,
};

EXPORT(int, sceNpAuthAbortRequest) {
    TRACY_FUNC(sceNpAuthAbortRequest);
    return UNIMPLEMENTED();
}

struct SceNpAuthRequestParameter {
    SceSize size;
    uint32_t version;
    Ptr<const char> serviceId;
    Ptr<const void> cookie;
    SceSize cookieSize;
    Ptr<const char> entitlementId;
    SceUInt32 consumedCount;
    Ptr<void> ticketCb; // int (*ticketCb)(SceNpAuthRequestId, int, void *);
    Ptr<void> cbArg;
};

EXPORT(int, sceNpAuthCreateStartRequest, const SceNpAuthRequestParameter *param) {
    TRACY_FUNC(sceNpAuthCreateStartRequest, param);
    STUBBED("Ticket callback is called from sceNpCheckCallback");
    NpAuthRequest request{ param->ticketCb.address(), param->cbArg.address() };
    request.fake_authentication = emuenv.cfg.current_config.psn_signed_in;
    if (request.fake_authentication) {
        std::optional<std::string> service_id;
        if (emuenv.cfg.fake_psn_custom_service_id) {
            service_id = std::string{}; // Explicit override; do not read the guest string.
        } else if (param->serviceId) {
            // Resolve every guest page separately, including the terminator.
            char value[25];
            const int length = strncpy_from_guest(emuenv.mem, value, param->serviceId.address(), sizeof(value));
            if (length >= 0 && length < static_cast<int>(sizeof(value)))
                service_id = std::string(value, length);
        }
        std::array<uint8_t, sizeof(uint64_t)> account_bytes{};
        const auto account_size = regmgr::get_bin_value(emuenv.regmgr, "/CONFIG/NP/", "account_id",
            account_bytes.data(), account_bytes.size());
        if (service_id && account_size == account_bytes.size()) {
            uint64_t account_id = 0;
            for (size_t i = 0; i < account_bytes.size(); ++i)
                account_id |= uint64_t(account_bytes[i]) << (8 * i);
            auto country = regmgr::get_str_value(emuenv.regmgr, "/CONFIG/NP/", "country");
            country = country.substr(0, country.find('\0'));
            request.ticket = np::make_fake_psn_ticket(emuenv.cfg, account_id,
                emuenv.io.user_name, country, *service_id);
        } else {
            LOG_ERROR("FAKE PSN AUTH: invalid Service ID or missing/malformed 8-byte registry Account ID");
        }
    }
    auto &auth = emuenv.np.auth_state;
    const std::lock_guard<std::mutex> lock(auth.access_mutex);
    const SceInt32 id = auth.next_request_id++;
    auth.requests.emplace(id, std::move(request));
    return id;
}

EXPORT(int, sceNpAuthDestroyRequest, SceInt32 id) {
    TRACY_FUNC(sceNpAuthDestroyRequest, id);
    auto &auth = emuenv.np.auth_state;
    const std::lock_guard<std::mutex> lock(auth.access_mutex);
    auth.requests.erase(id);
    return 0;
}

EXPORT(int, sceNpAuthGetEntitlementById) {
    TRACY_FUNC(sceNpAuthGetEntitlementById);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpAuthGetEntitlementByIdPrefix) {
    TRACY_FUNC(sceNpAuthGetEntitlementByIdPrefix);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpAuthGetEntitlementIdList) {
    TRACY_FUNC(sceNpAuthGetEntitlementIdList);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpAuthGetTicket, SceInt32 id, Ptr<void> buffer, SceSize length) {
    TRACY_FUNC(sceNpAuthGetTicket, id, buffer, length);
    const std::lock_guard<std::mutex> lock(emuenv.np.auth_state.access_mutex);
    const auto request = emuenv.np.auth_state.requests.find(id);
    if (request == emuenv.np.auth_state.requests.end())
        return -1;
    if (!request->second.fake_authentication)
        return UNIMPLEMENTED();
    const auto &ticket = request->second.ticket;
    if (!ticket || !buffer || length < ticket->size())
        return -1;
    const auto size = static_cast<uint32_t>(ticket->size());
    // Validate the entire destination first to avoid partially writing a ticket.
    if (!is_valid_addr_len(emuenv.mem, buffer.address(), size)
        || !copy_to_guest(emuenv.mem, buffer.address(), ticket->data(), size))
        return -1;
    return static_cast<int>(ticket->size());
}

EXPORT(int, sceNpAuthGetTicketParam) {
    TRACY_FUNC(sceNpAuthGetTicketParam);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpAuthInit) {
    TRACY_FUNC(sceNpAuthInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpAuthTerm) {
    TRACY_FUNC(sceNpAuthTerm);
    auto &auth = emuenv.np.auth_state;
    const std::lock_guard<std::mutex> lock(auth.access_mutex);
    auth.requests.clear();
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCmpNpId, np::SceNpId *npid1, np::SceNpId *npid2) {
    TRACY_FUNC(sceNpCmpNpId, npid1, npid2);

    if (npid1 == nullptr || npid2 == nullptr)
        return SCE_NP_UTIL_ERROR_INVALID_ARGUMENT;
    if (!npid1->isIdValid || !npid2->isIdValid)
        return SCE_NP_UTIL_ERROR_INVALID_NP_ID;
    if (std::strncmp(npid1->handle.data, npid2->handle.data, SCE_NP_ONLINEID_MAX_LENGTH) != 0)
        return SCE_NP_UTIL_ERROR_NOT_MATCH;

    if (std::memcmp(npid1->opt.unknown, npid2->opt.unknown, 4) != 0)
        return SCE_NP_UTIL_ERROR_NOT_MATCH;

    if (npid1->opt.platformType[0] == 0 && npid2->opt.platformType[0] == 0)
        return SCE_NP_UTIL_Ok;
    if (std::memcmp(&npid1->opt.platformType, &npid2->opt.platformType, 4) != 0)
        return SCE_NP_UTIL_ERROR_NOT_MATCH;

    return SCE_NP_UTIL_Ok;
}

EXPORT(int, sceNpCmpNpIdInOrder) {
    TRACY_FUNC(sceNpCmpNpIdInOrder);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCmpOnlineId) {
    TRACY_FUNC(sceNpCmpOnlineId);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommonBase64Encode) {
    TRACY_FUNC(sceNpCommonBase64Encode);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommonFreeNpServerName) {
    TRACY_FUNC(sceNpCommonFreeNpServerName);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommonGetNpEnviroment) {
    TRACY_FUNC(sceNpCommonGetNpEnviroment);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommonGetSystemSwVersion) {
    TRACY_FUNC(sceNpCommonGetSystemSwVersion);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommonMallocNpServerName) {
    TRACY_FUNC(sceNpCommonMallocNpServerName);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpGetPlatformType) {
    TRACY_FUNC(sceNpGetPlatformType);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSetPlatformType) {
    TRACY_FUNC(sceNpSetPlatformType);
    return UNIMPLEMENTED();
}

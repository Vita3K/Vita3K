// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <app/functions.h>
#include <pfsmgr/functions.h>
#include <regmgr/functions.h>
#include <util/log.h>

#include <stdexcept>
#include <system_error>

namespace app {

static bool recover_open_psid(const fs::path &vita_fs_path) {
    const auto ux0 = vita_fs_path / "ux0";
    const auto pending = pfsmgr::pending_open_psid(ux0);
    if (!pending)
        return true;
    if (pending->remove_id_dat) {
        const auto id_dat = ux0 / "id.dat";
        std::error_code ec;
        const auto status = fs::symlink_status(id_dat, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            LOG_ERROR("Cannot inspect ux0:id.dat: {}", ec.message());
            return false;
        }
        if (fs::exists(status)) {
            if (!fs::is_regular_file(status) && !fs::is_symlink(status)) {
                LOG_ERROR("Cannot remove ux0:id.dat: not a file");
                return false;
            }
            if (!fs::remove(id_dat, ec) && ec) {
                LOG_ERROR("Cannot remove ux0:id.dat: {}", ec.message());
                return false;
            }
        }
    }
    pfsmgr::commit_open_psid(ux0);
    return true;
}

void recover_savedata_open_psid(const fs::path &vita_fs_path) {
    if (!recover_open_psid(vita_fs_path))
        throw std::runtime_error("Cannot recover savedata OpenPSID transaction");
}

pfsmgr::OpenPsId get_savedata_open_psid(const fs::path &vita_fs_path) {
    recover_savedata_open_psid(vita_fs_path);
    return pfsmgr::get_or_create_open_psid(vita_fs_path / "ux0");
}

pfsmgr::SavedataIdentity get_savedata_identity(const fs::path &vita_fs_path, RegMgrState &regmgr_state) {
    constexpr auto category = "/CONFIG/NP/";
    constexpr auto name = "account_id";
    const auto account_info = regmgr::get_value_info(regmgr_state, category, name);
    pfsmgr::SavedataIdentity identity{};
    if (!account_info) {
        LOG_WARN("RegMgr /CONFIG/NP/account_id is unavailable; protected savedata will use account ID 0");
    } else {
        if (account_info->type != REG_TYPE_BIN || account_info->size != identity.account_id.size())
            throw std::runtime_error("The RegMgr account ID value has an invalid type or size");
        if (!regmgr::get_bin_value(regmgr_state, category, name, identity.account_id.data(), static_cast<uint32_t>(identity.account_id.size())))
            throw std::runtime_error("Cannot read the current RegMgr account ID");
    }
    identity.open_psid = get_savedata_open_psid(vita_fs_path);
    return identity;
}

static bool change_savedata_open_psid(const fs::path &vita_fs_path, const pfsmgr::OpenPsId &open_psid) {
    try {
        const auto previous = get_savedata_open_psid(vita_fs_path);
        const auto ux0 = vita_fs_path / "ux0";
        pfsmgr::stage_open_psid(ux0, open_psid, previous);
        if (recover_open_psid(vita_fs_path))
            return true;
    } catch (const std::runtime_error &exception) {
        LOG_ERROR("Cannot change savedata OpenPSID: {}", exception.what());
    }
    try {
        const auto ux0 = vita_fs_path / "ux0";
        if (pfsmgr::pending_open_psid(ux0))
            LOG_ERROR("The OpenPSID transaction is pending and must be recovered before launching an application");
        else if (pfsmgr::get_or_create_open_psid(ux0) == open_psid)
            LOG_ERROR("The OpenPSID was committed, but final directory synchronization failed");
    } catch (const std::runtime_error &exception) {
        LOG_ERROR("Cannot verify the OpenPSID transaction state: {}", exception.what());
    }
    return false;
}

bool import_savedata_identity(const fs::path &vita_fs_path, RegMgrState &regmgr_state, const pfsmgr::SavedataIdentity &identity) {
    constexpr auto category = "/CONFIG/NP/";
    constexpr auto name = "account_id";
    const auto account_info = regmgr::get_value_info(regmgr_state, category, name);
    if (!account_info || account_info->type != REG_TYPE_BIN || account_info->size != identity.account_id.size()) {
        LOG_ERROR("Cannot import savedata identity: The RegMgr account ID value is unavailable or has an invalid type or size");
        return false;
    }

    pfsmgr::AccountId previous_account_id{};
    if (!regmgr::get_bin_value(regmgr_state, category, name, previous_account_id.data(), static_cast<uint32_t>(previous_account_id.size()))) {
        LOG_ERROR("Cannot import savedata identity: Cannot read the current RegMgr account ID");
        return false;
    }

    const auto account_result = regmgr::set_bin_value_result(regmgr_state, category, name,
        identity.account_id.data(), static_cast<uint32_t>(identity.account_id.size()));
    if (account_result != regmgr::RegMgrSetResult::success) {
        LOG_ERROR("Cannot import savedata identity: Cannot update the RegMgr account ID (error {})", regmgr::set_result_to_error(account_result));
        if (account_result == regmgr::RegMgrSetResult::io_error) {
            const auto rollback_result = regmgr::set_bin_value_result(regmgr_state, category, name,
                previous_account_id.data(), static_cast<uint32_t>(previous_account_id.size()));
            if (rollback_result != regmgr::RegMgrSetResult::success)
                LOG_ERROR("Cannot import savedata identity: Restoring the previous account ID also failed (error {})", regmgr::set_result_to_error(rollback_result));
        }
        return false;
    }

    if (change_savedata_open_psid(vita_fs_path, identity.open_psid))
        return true;

    try {
        const auto ux0 = vita_fs_path / "ux0";
        if (pfsmgr::pending_open_psid(ux0)) {
            LOG_ERROR("Cannot safely roll back savedata identity import while the OpenPSID transaction is pending");
            return false;
        }
        if (pfsmgr::get_or_create_open_psid(ux0) == identity.open_psid) {
            LOG_ERROR("The imported OpenPSID was committed, but final directory synchronization failed");
            return false;
        }
    } catch (const std::runtime_error &exception) {
        LOG_ERROR("Cannot verify the OpenPSID state, so the imported account ID remains active: {}", exception.what());
        return false;
    }

    const auto rollback_result = regmgr::set_bin_value_result(regmgr_state, category, name,
        previous_account_id.data(), static_cast<uint32_t>(previous_account_id.size()));
    if (rollback_result != regmgr::RegMgrSetResult::success) {
        LOG_ERROR("Cannot complete savedata identity import: Restoring the previous account ID also failed (error {})", regmgr::set_result_to_error(rollback_result));
    }
    return false;
}

bool reset_account_id(RegMgrState &regmgr_state) {
    constexpr auto category = "/CONFIG/NP/";
    constexpr auto name = "account_id";
    const auto account_info = regmgr::get_value_info(regmgr_state, category, name);
    if (!account_info || account_info->type != REG_TYPE_BIN || account_info->size != pfsmgr::AccountId{}.size()) {
        LOG_ERROR("Cannot reset Account ID: the RegMgr account ID value is unavailable or has an invalid type or size");
        return false;
    }

    const pfsmgr::AccountId zero_account_id{};
    const auto result = regmgr::set_bin_value_result(regmgr_state, category, name,
        zero_account_id.data(), static_cast<uint32_t>(zero_account_id.size()));
    if (result != regmgr::RegMgrSetResult::success) {
        LOG_ERROR("Cannot reset Account ID: cannot update the RegMgr account ID (error {})", regmgr::set_result_to_error(result));
        return false;
    }

    return true;
}

bool reset_savedata_open_psid(const fs::path &vita_fs_path) {
    const auto open_psid = pfsmgr::generate_open_psid();
    if (!open_psid) {
        LOG_ERROR("Cannot generate emulated OpenPSID");
        return false;
    }
    return change_savedata_open_psid(vita_fs_path, *open_psid);
}

bool reset_console_id(const fs::path &vita_fs_path, int product_code, uint16_t product_sub_code) {
    try {
        pfsmgr::reset_console_id(vita_fs_path / "ux0", product_code, product_sub_code);
        return true;
    } catch (const std::runtime_error &exception) {
        LOG_ERROR("Cannot reset emulated Console ID: {}", exception.what());
        return false;
    }
}

} // namespace app

// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <app/functions.h>
#include <pfsmgr/functions.h>
#include <util/log.h>

#include <stdexcept>

namespace app {

static bool recover_open_psid(const fs::path &vita_fs_path, std::string &error) {
    const auto ux0 = vita_fs_path / "ux0";
    const auto pending = pfsmgr::pending_open_psid(ux0);
    if (!pending)
        return true;
    if (pending->remove_id_dat) {
        const auto id_dat = ux0 / "id.dat";
        std::error_code ec;
        const auto status = fs::symlink_status(id_dat, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            error = "Cannot inspect ux0:id.dat: " + ec.message();
            LOG_ERROR("{}", error);
            return false;
        }
        if (fs::exists(status)) {
            if (!fs::is_regular_file(status) && !fs::is_symlink(status)) {
                error = "Cannot remove ux0:id.dat: not a file";
                LOG_ERROR("{}", error);
                return false;
            }
            if (!fs::remove(id_dat, ec) && ec) {
                error = "Cannot remove ux0:id.dat: " + ec.message();
                LOG_ERROR("{}", error);
                return false;
            }
        }
    }
    pfsmgr::commit_open_psid(ux0);
    return true;
}

void recover_savedata_open_psid(const fs::path &vita_fs_path) {
    std::string error;
    if (!recover_open_psid(vita_fs_path, error))
        throw std::runtime_error(error);
}

pfsmgr::OpenPsId get_savedata_open_psid(const fs::path &vita_fs_path) {
    recover_savedata_open_psid(vita_fs_path);
    return pfsmgr::get_or_create_open_psid(vita_fs_path / "ux0");
}

bool import_savedata_open_psid(const fs::path &vita_fs_path, const pfsmgr::OpenPsId &open_psid, std::string &error) {
    try {
        const auto previous = get_savedata_open_psid(vita_fs_path);
        const auto ux0 = vita_fs_path / "ux0";
        pfsmgr::stage_open_psid(ux0, open_psid, previous);
        if (recover_open_psid(vita_fs_path, error))
            return true;
    } catch (const std::runtime_error &exception) {
        error = exception.what();
        LOG_ERROR("Cannot change savedata OpenPSID: {}", error);
    }
    error += " (the OpenPSID transaction may be pending and must be recovered before launching an application)";
    return false;
}

bool reset_savedata_open_psid(const fs::path &vita_fs_path, std::string &error) {
    const auto open_psid = pfsmgr::generate_open_psid();
    if (!open_psid) {
        error = "Cannot generate emulated OpenPSID";
        return false;
    }
    return import_savedata_open_psid(vita_fs_path, *open_psid, error);
}

bool reset_console_id(const fs::path &vita_fs_path, int product_code, uint16_t product_sub_code, std::string &error) {
    try {
        pfsmgr::reset_console_id(vita_fs_path / "ux0", product_code, product_sub_code);
        return true;
    } catch (const std::runtime_error &exception) {
        error = exception.what();
        LOG_ERROR("Cannot reset emulated Console ID: {}", error);
        return false;
    }
}

} // namespace app
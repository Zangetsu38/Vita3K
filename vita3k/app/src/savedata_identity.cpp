// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <app/functions.h>
#include <pfsmgr/functions.h>
#include <regmgr/functions.h>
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

pfsmgr::SavedataIdentity get_savedata_identity(const fs::path &vita_fs_path, RegMgrState &regmgr_state) {
    constexpr auto category = "/CONFIG/NP/";
    constexpr auto name = "account_id";
    const auto account_info = regmgr::get_value_info(regmgr_state, category, name);
    if (!account_info || account_info->type != REG_TYPE_BIN || account_info->size != pfsmgr::AccountId{}.size())
        throw std::runtime_error("The RegMgr account ID value is unavailable or has an invalid type or size");

    pfsmgr::SavedataIdentity identity{};
    if (!regmgr::get_bin_value(regmgr_state, category, name, identity.account_id.data(), static_cast<uint32_t>(identity.account_id.size())))
        throw std::runtime_error("Cannot read the current RegMgr account ID");
    identity.open_psid = get_savedata_open_psid(vita_fs_path);
    return identity;
}

static bool change_savedata_open_psid(const fs::path &vita_fs_path, const pfsmgr::OpenPsId &open_psid, std::string &error) {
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
    try {
        const auto ux0 = vita_fs_path / "ux0";
        if (pfsmgr::pending_open_psid(ux0))
            error += " (the OpenPSID transaction is pending and must be recovered before launching an application)";
        else if (pfsmgr::get_or_create_open_psid(ux0) == open_psid)
            error += " (the OpenPSID was committed, but final directory synchronization failed)";
    } catch (const std::runtime_error &exception) {
        error += " (cannot verify the OpenPSID transaction state: ";
        error += exception.what();
        error += ")";
    }
    return false;
}

bool import_savedata_identity(const fs::path &vita_fs_path, RegMgrState &regmgr_state, const pfsmgr::SavedataIdentity &identity, std::string &error) {
    constexpr auto category = "/CONFIG/NP/";
    constexpr auto name = "account_id";
    const auto account_info = regmgr::get_value_info(regmgr_state, category, name);
    if (!account_info || account_info->type != REG_TYPE_BIN || account_info->size != identity.account_id.size()) {
        error = "The RegMgr account ID value is unavailable or has an invalid type or size";
        LOG_ERROR("Cannot import savedata identity: {}", error);
        return false;
    }

    pfsmgr::AccountId previous_account_id{};
    if (!regmgr::get_bin_value(regmgr_state, category, name, previous_account_id.data(), static_cast<uint32_t>(previous_account_id.size()))) {
        error = "Cannot read the current RegMgr account ID";
        LOG_ERROR("Cannot import savedata identity: {}", error);
        return false;
    }

    try {
        (void)get_savedata_open_psid(vita_fs_path);
    } catch (const std::runtime_error &exception) {
        error = exception.what();
        LOG_ERROR("Cannot import savedata identity: {}", error);
        return false;
    }

    const auto account_result = regmgr::set_bin_value_result(regmgr_state, category, name,
        identity.account_id.data(), static_cast<uint32_t>(identity.account_id.size()));
    if (account_result != regmgr::RegMgrSetResult::success) {
        error = "Cannot update the RegMgr account ID (error " + std::to_string(regmgr::set_result_to_error(account_result)) + ")";
        if (account_result == regmgr::RegMgrSetResult::io_error) {
            const auto rollback_result = regmgr::set_bin_value_result(regmgr_state, category, name,
                previous_account_id.data(), static_cast<uint32_t>(previous_account_id.size()));
            if (rollback_result != regmgr::RegMgrSetResult::success)
                error += "; restoring the previous account ID also failed (error " + std::to_string(regmgr::set_result_to_error(rollback_result)) + ")";
        }
        LOG_ERROR("Cannot import savedata identity: {}", error);
        return false;
    }

    if (change_savedata_open_psid(vita_fs_path, identity.open_psid, error))
        return true;

    try {
        const auto ux0 = vita_fs_path / "ux0";
        if (pfsmgr::pending_open_psid(ux0) || pfsmgr::get_or_create_open_psid(ux0) == identity.open_psid)
            return false;
    } catch (const std::runtime_error &exception) {
        error += "; cannot verify the OpenPSID state, so the imported account ID remains active: ";
        error += exception.what();
        LOG_ERROR("Cannot complete savedata identity import: {}", error);
        return false;
    }

    const auto rollback_result = regmgr::set_bin_value_result(regmgr_state, category, name,
        previous_account_id.data(), static_cast<uint32_t>(previous_account_id.size()));
    if (rollback_result != regmgr::RegMgrSetResult::success) {
        error += "; restoring the previous account ID also failed (error " + std::to_string(regmgr::set_result_to_error(rollback_result)) + ")";
        LOG_ERROR("Cannot complete savedata identity import: {}", error);
    }
    return false;
}

bool reset_account_id(RegMgrState &regmgr_state, std::string &error) {
    constexpr auto category = "/CONFIG/NP/";
    constexpr auto name = "account_id";
    const auto account_info = regmgr::get_value_info(regmgr_state, category, name);
    if (!account_info || account_info->type != REG_TYPE_BIN || account_info->size != pfsmgr::AccountId{}.size()) {
        error = "The RegMgr account ID value is unavailable or has an invalid type or size";
        LOG_ERROR("Cannot reset Account ID: {}", error);
        return false;
    }

    const pfsmgr::AccountId zero_account_id{};
    const auto result = regmgr::set_bin_value_result(regmgr_state, category, name,
        zero_account_id.data(), static_cast<uint32_t>(zero_account_id.size()));
    if (result != regmgr::RegMgrSetResult::success) {
        error = "Cannot reset the RegMgr account ID (error " + std::to_string(regmgr::set_result_to_error(result)) + ")";
        LOG_ERROR("Cannot reset Account ID: {}", error);
        return false;
    }

    return true;
}

bool reset_savedata_open_psid(const fs::path &vita_fs_path, std::string &error) {
    const auto open_psid = pfsmgr::generate_open_psid();
    if (!open_psid) {
        error = "Cannot generate emulated OpenPSID";
        return false;
    }
    return change_savedata_open_psid(vita_fs_path, *open_psid, error);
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

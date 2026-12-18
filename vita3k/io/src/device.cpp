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

#include <algorithm>
#include <cctype>

#include <io/device.h>

namespace device {

std::string construct_normalized_path(const VitaIoDevice dev, const std::string &path, const std::string &ext) {
    const auto device_path = get_device_string(dev, true);
    if (path.empty()) { // Wants the device only
        auto ret = device_path + "/";
        return ret;
    }

    // Normalize the path
    auto normalized = path;
    normalized.front() == '/' ? normalized = device_path + normalized : normalized = device_path + '/' + normalized;

    if (!ext.empty()) {
        if (fs::path(normalized).has_extension()) {
            const auto last_index = normalized.find_last_of('.');
            normalized = normalized.substr(0, last_index + 1) + ext;
        }
        normalized += '.' + ext;
    }

    return normalized;
}

std::string remove_device_from_path(const std::string &path, const VitaIoDevice device, const std::string &mod_path) {
    if (device == VitaIoDevice::_INVALID)
        return {};
    // Trim the path to include only the substring after the device string
    const auto device_length = get_device_string(device, true).length();
    auto out = path;
    out = out.substr(device_length, out.size());
    if (!mod_path.empty())
        !out.empty() && out.front() == '/' ? out = mod_path + out : out = mod_path + '/' + out;
    if (!out.empty() && out.front() == '/')
        out = out.substr(1, out.length());

    return out;
}

VitaIoDevice get_device(const std::string &path) {
    if (path.empty())
        return VitaIoDevice::_INVALID;

    const auto colon = path.find_first_of(':');
    if (colon == std::string::npos)
        return VitaIoDevice::_INVALID;

    auto p = path.substr(0, colon);
    std::ranges::transform(p, p.begin(), [](unsigned char c) {
        return std::tolower(c);
    });
    VitaIoDevice result;
    if (boost::describe::enum_from_string(p.c_str(), result))
        return result;
    else
        return VitaIoDevice::_INVALID;
}

std::optional<VitaPartition> get_partition(const VitaIoDevice dev) {
    switch (dev) {
    case VitaIoDevice::os0:
        return VitaPartition::os0;
    case VitaIoDevice::vs0:
        return VitaPartition::vs0;
    case VitaIoDevice::vd0:
        return VitaPartition::vd0;
    case VitaIoDevice::tm0:
        return VitaPartition::tm0;
    case VitaIoDevice::ur0:
        return VitaPartition::ur0;
    case VitaIoDevice::ud0:
        return VitaPartition::ud0;
    case VitaIoDevice::sa0:
        return VitaPartition::sa0;
    case VitaIoDevice::pd0:
        return VitaPartition::pd0;
    case VitaIoDevice::ux0:
        return VitaPartition::ux0;
    case VitaIoDevice::imc0:
        return VitaPartition::imc0;
    case VitaIoDevice::xmc0:
        return VitaPartition::xmc0;
    case VitaIoDevice::gro0:
        return VitaPartition::gro0;
    case VitaIoDevice::grw0:
        return VitaPartition::grw0;
    default:
        return std::nullopt;
    }
}

std::optional<VitaDrive> get_drive(const VitaIoDevice dev) {
    switch (dev) {
    case VitaIoDevice::addcont0:
        return VitaDrive::addcont0;
    case VitaIoDevice::app0:
        return VitaDrive::app0;
    case VitaIoDevice::cache0:
        return VitaDrive::cache0;
    case VitaIoDevice::host0:
        return VitaDrive::host0;
    case VitaIoDevice::music0:
        return VitaDrive::music0;
    case VitaIoDevice::photo0:
        return VitaDrive::photo0;
    case VitaIoDevice::savedata0:
        return VitaDrive::savedata0;
    case VitaIoDevice::savedata1:
        return VitaDrive::savedata1;
    case VitaIoDevice::sd0:
        return VitaDrive::sd0;
    case VitaIoDevice::uma0:
        return VitaDrive::uma0;
    case VitaIoDevice::video0:
        return VitaDrive::video0;
    default:
        return std::nullopt;
    }
}

VitaBlockDevice get_block_device(const VitaIoDevice dev) {
    switch (dev) {
    case VitaIoDevice::os0:
    case VitaIoDevice::vs0:
    case VitaIoDevice::vd0:
    case VitaIoDevice::tm0:
    case VitaIoDevice::ur0:
    case VitaIoDevice::ud0:
    case VitaIoDevice::sa0:
    case VitaIoDevice::pd0:
    case VitaIoDevice::imc0:
        return VitaBlockDevice::internal_flash;
    case VitaIoDevice::ux0:
    case VitaIoDevice::xmc0:
    case VitaIoDevice::addcont0:
    case VitaIoDevice::app0:
    case VitaIoDevice::cache0:
    case VitaIoDevice::music0:
    case VitaIoDevice::photo0:
    case VitaIoDevice::savedata0:
    case VitaIoDevice::savedata1:
    case VitaIoDevice::video0:
        return VitaBlockDevice::memory_card;
    case VitaIoDevice::gro0:
    case VitaIoDevice::grw0:
        return VitaBlockDevice::game_card;
    case VitaIoDevice::uma0:
        return VitaBlockDevice::usb;
    case VitaIoDevice::sd0:
        return VitaBlockDevice::sd;
    default:
        return VitaBlockDevice::_INVALID;
    }
}

VitaIoDevice get_device(const VitaPartition partition) {
    switch (partition) {
    case VitaPartition::os0:
        return VitaIoDevice::os0;
    case VitaPartition::vs0:
        return VitaIoDevice::vs0;
    case VitaPartition::vd0:
        return VitaIoDevice::vd0;
    case VitaPartition::tm0:
        return VitaIoDevice::tm0;
    case VitaPartition::ur0:
        return VitaIoDevice::ur0;
    case VitaPartition::ud0:
        return VitaIoDevice::ud0;
    case VitaPartition::sa0:
        return VitaIoDevice::sa0;
    case VitaPartition::pd0:
        return VitaIoDevice::pd0;
    case VitaPartition::ux0:
        return VitaIoDevice::ux0;
    case VitaPartition::imc0:
        return VitaIoDevice::imc0;
    case VitaPartition::xmc0:
        return VitaIoDevice::xmc0;
    case VitaPartition::gro0:
        return VitaIoDevice::gro0;
    case VitaPartition::grw0:
        return VitaIoDevice::grw0;
    case VitaPartition::_INVALID:
        return VitaIoDevice::_INVALID;
    }
    return VitaIoDevice::_INVALID;
}

VitaIoDevice get_device(const VitaDrive drive) {
    switch (drive) {
    case VitaDrive::addcont0:
        return VitaIoDevice::addcont0;
    case VitaDrive::app0:
        return VitaIoDevice::app0;
    case VitaDrive::cache0:
        return VitaIoDevice::cache0;
    case VitaDrive::host0:
        return VitaIoDevice::host0;
    case VitaDrive::music0:
        return VitaIoDevice::music0;
    case VitaDrive::photo0:
        return VitaIoDevice::photo0;
    case VitaDrive::savedata0:
        return VitaIoDevice::savedata0;
    case VitaDrive::savedata1:
        return VitaIoDevice::savedata1;
    case VitaDrive::sd0:
        return VitaIoDevice::sd0;
    case VitaDrive::uma0:
        return VitaIoDevice::uma0;
    case VitaDrive::video0:
        return VitaIoDevice::video0;
    case VitaDrive::_INVALID:
        return VitaIoDevice::_INVALID;
    }
    return VitaIoDevice::_INVALID;
}

bool is_partition(const VitaIoDevice dev) {
    return get_partition(dev).has_value();
}

bool is_drive(const VitaIoDevice dev) {
    return get_drive(dev).has_value();
}

std::string get_device_string(const VitaIoDevice dev, const bool with_colon) {
    return with_colon ? std::string(boost::describe::enum_to_string(dev, "")).append(":") : boost::describe::enum_to_string(dev, "");
}

std::string get_device_string(const VitaPartition partition, const bool with_colon) {
    return with_colon ? std::string(boost::describe::enum_to_string(partition, "")).append(":") : boost::describe::enum_to_string(partition, "");
}

std::string get_device_string(const VitaDrive drive, const bool with_colon) {
    return with_colon ? std::string(boost::describe::enum_to_string(drive, "")).append(":") : boost::describe::enum_to_string(drive, "");
}

std::string remove_duplicate_device(const std::string &path, VitaIoDevice &device) {
    auto cur_path = remove_device_from_path(path, device);
    if (get_device(cur_path) != VitaIoDevice::_INVALID) {
        device = get_device(cur_path);
        if (cur_path.find_first_of(':') != std::string::npos)
            cur_path = remove_duplicate_device(cur_path, device);
        return cur_path;
    }

    return path;
}

fs::path construct_emulated_path(const VitaIoDevice dev, const fs::path &path, const fs::path &base_path, const bool redirect_pwd, const std::string &ext) {
    if (redirect_pwd && dev == VitaIoDevice::host0) {
        return fs::current_path() / path;
    }
    return fs_utils::construct_file_name(base_path, get_device_string(dev, false), path, ext);
}

} // namespace device

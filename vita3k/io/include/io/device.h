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

#include <io/VitaIoDevice.h>

#include <util/fs.h>

#include <optional>
#include <string>

namespace device {

/**
 * \brief Get a Vita device from a given path.
 * \param path The input path to be tested.
 * \return The path's root as an enumeration. Otherwise, VitaIoDevice::_INVALID.
 */
VitaIoDevice get_device(const std::string &path);

/**
 * \brief Get the partition a Vita device names, if it names one.
 * \param dev The input Vita device.
 * \return The matching partition. Otherwise, std::nullopt.
 */
std::optional<VitaPartition> get_partition(const VitaIoDevice dev);

/**
 * \brief Get the drive a Vita device names, if it names one.
 * \param dev The input Vita device.
 * \return The matching drive. Otherwise, std::nullopt.
 */
std::optional<VitaDrive> get_drive(const VitaIoDevice dev);

/**
 * \brief Get the block device that backs a Vita device.
 * \param dev The input Vita device.
 * \return The backing block device. Otherwise, VitaBlockDevice::_INVALID.
 */
VitaBlockDevice get_block_device(const VitaIoDevice dev);

/**
 * \brief Get the Vita device that names a partition.
 * \param partition The input partition.
 * \return The matching Vita device. Otherwise, VitaIoDevice::_INVALID.
 */
VitaIoDevice get_device(const VitaPartition partition);

/**
 * \brief Get the Vita device that names a drive.
 * \param drive The input drive.
 * \return The matching Vita device. Otherwise, VitaIoDevice::_INVALID.
 */
VitaIoDevice get_device(const VitaDrive drive);

/**
 * \brief Tell if a Vita device names a partition.
 * \param dev The input Vita device.
 * \return True if the device names a partition.
 */
bool is_partition(const VitaIoDevice dev);

/**
 * \brief Tell if a Vita device names a drive.
 * \param dev The input Vita device.
 * \return True if the device names a drive.
 */
bool is_drive(const VitaIoDevice dev);

/**
 * \brief Get a valid Vita device as a string.
 * \param dev The input Vita device needed.
 * \param with_colon Output the string appended with a colon (default: false)
 * \return A string version of the Vita device.
 */
std::string get_device_string(const VitaIoDevice dev, const bool with_colon = false);

/**
 * \brief Get a valid partition as a string.
 * \param partition The input partition needed.
 * \param with_colon Output the string appended with a colon (default: false)
 * \return A string version of the partition.
 */
std::string get_device_string(const VitaPartition partition, const bool with_colon = false);

/**
 * \brief Get a valid drive as a string.
 * \param drive The input drive needed.
 * \param with_colon Output the string appended with a colon (default: false)
 * \return A string version of the drive.
 */
std::string get_device_string(const VitaDrive drive, const bool with_colon = false);

/**
 * \brief Construct a normalized path (optionally with an extension) to be outputted onto the Vita.
 * \param dev The input Vita device.
 * \param path The Vita location needed.
 * \param ext The extension of the file (optional).
 * \return An std::string of a real Vita translated path.
 */
std::string construct_normalized_path(VitaIoDevice dev, const std::string &path, const std::string &ext = "");

/**
 * \brief Remove a device string from the path, and optionally prepend it with a different string.
 * \param path Input path to be modified.
 * \param device The device to be removed.
 * \param mod_path The new path to prepend the path (optional).
 * \return The string without the device, normalized.
 */
std::string remove_device_from_path(const std::string &path, VitaIoDevice device, const std::string &mod_path = "");

/**
 * \brief Used for removing an extra device from a path. (Note: Not intended to be a permanent solution.)
 * \param path The input Vita path.
 * \param device The device to be removed.
 * \return New path without the duplicate device.
 */
std::string remove_duplicate_device(const std::string &path, VitaIoDevice &device);

/**
 * \brief Construct the emulated Vita path (optionally with an extension).
 * \param dev The input Vita device used.
 * \param path The path of the file.
 * \param base_path The main output for the file.
 * \param ext The extension of the file (optional).
 * \return A complete Boost.Filesystem path normalized.
 */
fs::path construct_emulated_path(const VitaIoDevice dev, const fs::path &path, const fs::path &base_path, const bool redirect_pwd = false, const std::string &ext = "");

} // namespace device

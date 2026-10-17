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

#define Ptr MacTypesPtr
#import <CoreWLAN/CoreWLAN.h>
#import <Foundation/Foundation.h>
#undef Ptr

#include <util/log.h>

#include <optional>
#include <string>

namespace net_utils {

std::optional<std::string> get_connected_wifi_ssid_macos(const std::string &interface_name) {
    @autoreleasepool {
        NSString *name = [NSString stringWithUTF8String:interface_name.c_str()];
        if (!name) {
            LOG_WARN("Cannot convert the selected macOS Wi-Fi interface name");
            return std::nullopt;
        }
        CWWiFiClient *client = [CWWiFiClient sharedWiFiClient];
        CWInterface *interface = [client interfaceWithName:name];
        if (!interface) {
            LOG_WARN("Cannot retrieve the selected macOS Wi-Fi interface");
            return std::nullopt;
        }
        NSString *ssid = [interface ssid];
        if (!ssid) {
            LOG_WARN("Cannot retrieve a valid SSID from the selected macOS Wi-Fi interface");
            return std::nullopt;
        }
        NSData *bytes = [ssid dataUsingEncoding:NSUTF8StringEncoding];
        if (!bytes || [bytes length] == 0 || [bytes length] > 32) {
            LOG_WARN("Cannot retrieve a valid SSID from the selected macOS Wi-Fi interface");
            return std::nullopt;
        }
        return std::string(static_cast<const char *>([bytes bytes]), static_cast<size_t>([bytes length]));
    }
}

} // namespace net_utils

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

#include "../SceAppMgr/SceAppMgr.h"

#include <appmgr/functions.h>
#include <kernel/state.h>
#include <net/state.h>
#include <net/types.h>

EXPORT(unsigned int, sceWlanGetConfiguration) {
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return static_cast<unsigned int>(process_network_context.error());

    const auto configuration = emuenv.net.wlan_configuration.get();
    return configuration.value;
}

EXPORT(int, sceWlanGetWakeOnTargetProcess) {
    LOG_INFO("sceWlanGetWakeOnTargetProcess called, Unimplemented");
    return UNIMPLEMENTED();
}

EXPORT(int, sceWlanRegisterCallback) {
    LOG_INFO("sceWlanRegisterCallback called, Unimplemented");
    return UNIMPLEMENTED();
}

EXPORT(int, sceWlanSetConfiguration, int configuration) {
    if (configuration < 0 || configuration > 3)
        return RET_ERROR(SCE_NET_ERROR_EINVAL);

    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return RET_ERROR(process_network_context.error());

    emuenv.net.wlan_configuration.set(configuration);
    return 0;
}

EXPORT(int, sceWlanUnregisterCallback) {
    LOG_INFO("sceWlanUnregisterCallback called, Unimplemented");
    return UNIMPLEMENTED();
}

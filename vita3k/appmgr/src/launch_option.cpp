// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <appmgr/functions.h>

bool appmgr_launch_option_supported(const AppMgrLaunchOption &option, bool allow_flags) {
    return (allow_flags || !option.flags) && !option.param_result
        && option.enlarge_game_memory_size <= 109;
}

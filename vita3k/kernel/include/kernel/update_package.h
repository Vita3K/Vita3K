// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <kernel/types.h>
#include <mem/ptr.h>

#include <array>
#include <cstddef>
#include <mutex>

struct SceKernelSpackageArgs {
    SceSize arg_size;
    SceUInt32 package_type;
    Ptr<void> addr;
    SceSize size;
    SceUInt32 flags;
    SceUInt32 extension[2];
    Ptr<SceUInt32> seq_no;
    Ptr<SceUInt32> result;
    Ptr<SceUInt32> progress;
    Ptr<SceUInt32> written_rates;
};

static_assert(sizeof(SceKernelSpackageArgs) == 0x2C);
static_assert(offsetof(SceKernelSpackageArgs, flags) == 0x10);
static_assert(offsetof(SceKernelSpackageArgs, seq_no) == 0x1C);

struct UpdateSpackageStatus {
    SceUInt32 request_id{};
    SceUInt32 seq_no{};
    SceUInt32 result{};
    SceUInt32 progress{};
    SceUInt32 written_rates{};
    bool initialized{};
    Ptr<void> buffer{};
};

class UpdateSpackageProcess {
public:
    SceInt32 begin(const char *export_name, SceUInt32 node_type, Ptr<void> buffer, SceUInt32 &request_id);
    SceInt32 finish(const char *export_name, SceUInt32 node_type, SceUInt32 request_id, SceUInt32 result);
    SceInt32 cancel(const char *export_name, SceUInt32 node_type, SceUInt32 request_id);
    SceInt32 get_status(const char *export_name, SceUInt32 node_type, SceUInt32 request_id, UpdateSpackageStatus &status);

private:
    std::mutex mutex;
    std::array<UpdateSpackageStatus, 3> statuses{};
    SceUInt32 request_id_counter{};
    SceUInt32 last_result{};
};

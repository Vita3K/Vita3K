#pragma once

#include <util/types.h>

#include <cstddef>

struct SceSelfEbootParam {
    SceUInt32 reserved = 0;
    SceUInt32 attribute = 0;
    SceUInt32 phcont_mem_size_kb = 0;
    SceUInt32 app_mem_size_kb = 0;
    SceUInt32 max_fd = 0;
    SceUInt32 max_dir = 0;
    SceUInt32 primary_resource_quota = 0;
    SceUInt32 secondary_resource_quota = 0;
    SceUInt8 padding[0xE0]{};
};

static_assert(sizeof(SceSelfEbootParam) == 0x100);
static_assert(offsetof(SceSelfEbootParam, attribute) == 0x04);
static_assert(offsetof(SceSelfEbootParam, phcont_mem_size_kb) == 0x08);
static_assert(offsetof(SceSelfEbootParam, app_mem_size_kb) == 0x0C);
static_assert(offsetof(SceSelfEbootParam, max_fd) == 0x10);
static_assert(offsetof(SceSelfEbootParam, max_dir) == 0x14);
static_assert(offsetof(SceSelfEbootParam, primary_resource_quota) == 0x18);
static_assert(offsetof(SceSelfEbootParam, secondary_resource_quota) == 0x1C);
static_assert(offsetof(SceSelfEbootParam, padding) == 0x20);

#include <kernel/update_mgr.h>
#include <kernel/update_package.h>
#include <util/log.h>

#include <algorithm>

namespace {
bool valid_node_type(SceUInt32 node_type) {
    return node_type >= 1 && node_type <= 3;
}
} // namespace

SceInt32 UpdateSpackageProcess::begin(const char *export_name, SceUInt32 node_type, Ptr<void> buffer, SceUInt32 &request_id) {
    if (!valid_node_type(node_type))
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);

    const std::lock_guard lock(mutex);
    auto &status = statuses[node_type - 1];
    if (status.initialized && status.progress != 5)
        return RET_ERROR(SCE_SBL_US_ERROR_BUSY);

    do {
        ++request_id_counter;
    } while (!request_id_counter || std::any_of(statuses.begin(), statuses.end(), [&](const auto &entry) {
        return entry.initialized && entry.request_id == request_id_counter;
    }));

    status = { request_id_counter, 1, 0, 1, 0, true, buffer };
    request_id = request_id_counter;
    return SCE_KERNEL_OK;
}

SceInt32 UpdateSpackageProcess::finish(const char *export_name, SceUInt32 node_type, SceUInt32 request_id, SceUInt32 result) {
    if (!valid_node_type(node_type))
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);

    const std::lock_guard lock(mutex);
    auto &status = statuses[node_type - 1];
    if (!status.initialized)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_STATE);
    if (status.request_id != request_id)
        return RET_ERROR(SCE_SBL_US_ERROR_NOT_FOUND);
    if (status.progress == 5)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_STATE);

    ++status.seq_no;
    status.result = result;
    status.progress = 5;
    last_result = result;
    return SCE_KERNEL_OK;
}

SceInt32 UpdateSpackageProcess::cancel(const char *export_name, SceUInt32 node_type, SceUInt32 request_id) {
    if (!valid_node_type(node_type))
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);

    const std::lock_guard lock(mutex);
    auto &status = statuses[node_type - 1];
    if (!status.initialized || status.request_id != request_id)
        return RET_ERROR(SCE_SBL_US_ERROR_NOT_FOUND);
    status = {};
    return SCE_KERNEL_OK;
}

SceInt32 UpdateSpackageProcess::get_status(const char *export_name, SceUInt32 node_type, SceUInt32 request_id, UpdateSpackageStatus &status) {
    if (!valid_node_type(node_type))
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_ARGUMENT);

    const std::lock_guard lock(mutex);
    const auto &current = statuses[node_type - 1];
    if (!current.initialized)
        return RET_ERROR(SCE_SBL_US_ERROR_INVALID_STATE);
    if (request_id && current.request_id != request_id)
        return RET_ERROR(SCE_SBL_US_ERROR_NOT_FOUND);

    status = current;
    if (!request_id)
        status.result = last_result;
    return SCE_KERNEL_OK;
}
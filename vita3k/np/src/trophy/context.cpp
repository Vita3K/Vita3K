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

#include <io/device.h>
#include <io/functions.h>
#include <io/io.h>
#include <io/state.h>
#include <np/functions.h>
#include <np/state.h>
#include <np/trophy/context.h>
#include <np/trophy/progress_files.h>
#include <np/trophy/trophy_mount.h>

#include <rtc/rtc.h>
#include <util/log.h>

#include <pugixml.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <optional>
#include <string_view>

namespace np::trophy {
Context::Context(const CommunicationID &comm_id, IOState *io, const SceUID trophy_stream, const std::string &output_progress_path)
    : comm_id(comm_id)
    , trophy_file_stream(trophy_stream)
    , trophy_progress_output_file_path(output_progress_path)
    , io(io) {
    trophy_group_ids.fill(-1);
    platinum_trophy_links.fill(-1);
    trophy_file.read_func = [io, trophy_stream](void *dest, std::uint32_t amount) -> bool {
        const int read = read_file(dest, *io, trophy_stream, amount, "parse_trophy_file");
        return read >= 0 && static_cast<std::uint32_t>(read) == amount;
    };

    trophy_file.seek_func = [io, trophy_stream](std::uint32_t amount) -> bool {
        return seek_file(trophy_stream, amount, SCE_SEEK_SET, *io, "parse_trophy_file") >= 0;
    };
}

Context::Context() {
    trophy_group_ids.fill(-1);
    platinum_trophy_links.fill(-1);
}

#define SET_TROPHY_BIT(arr, bit) arr[(bit) >> 5] |= (1 << ((bit) & 31))

static bool read_trophy_entry_to_buffer(TRPFile &trophy_file, const char *fname, std::string &buffer) {
    // Read the trophy config
    const std::int32_t eidx = trophy_file.search_file(fname);

    if (eidx == -1) {
        return false;
    }

    buffer.resize(trophy_file.entries[eidx].size);

    // Read
    std::uint32_t pointee = 0;
    trophy_file.get_entry_data(static_cast<std::uint32_t>(eidx), [&](void *source, std::uint32_t amount) {
        std::memcpy(&buffer[pointee], source, amount);
        pointee += amount;

        return true;
    });

    return true;
}

int Context::copy_file_data_from_trophy_file(const char *filename, void *buffer, SceSize *size) {
    const std::int32_t file_index = trophy_file.search_file(filename);

    if (file_index == -1)
        return false;

    if (!buffer) {
        // Set the needed size for the target buffer
        *size = static_cast<SceSize>(trophy_file.entries[file_index].size);
        return 0;
    }

    // Do buffer copy
    *size = std::min<SceSize>(static_cast<SceSize>(trophy_file.entries[file_index].size),
        *size);

    std::uint32_t size_left = *size;

    trophy_file.get_entry_data(static_cast<std::uint32_t>(file_index), [&](void *source, std::uint32_t source_size) -> bool {
        if (size_left == 0)
            return false;

        source_size = std::min<std::uint32_t>(size_left, source_size);
        std::copy_n(static_cast<std::uint8_t *>(source), source_size, static_cast<std::uint8_t *>(buffer));

        buffer = static_cast<std::uint8_t *>(buffer) + source_size;
        return true;
    });

    return 0;
}

static std::optional<uint32_t> parse_trophy_version(std::string_view value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
        value.remove_prefix(1);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
        value.remove_suffix(1);

    const size_t separator = value.find('.');
    if (separator == std::string_view::npos || separator == 0 || separator + 1 == value.size())
        return std::nullopt;

    uint32_t major = 0;
    uint32_t minor = 0;
    const auto major_result = std::from_chars(value.data(), value.data() + separator, major);
    const auto minor_result = std::from_chars(value.data() + separator + 1,
        value.data() + value.size(), minor);
    if (major_result.ec != std::errc{} || major_result.ptr != value.data() + separator
        || minor_result.ec != std::errc{} || minor_result.ptr != value.data() + value.size()
        || major > 0xFFFF || minor > 0xFFFF) {
        return std::nullopt;
    }
    return (major << 16) | minor;
}

static ProgressFileData make_progress_file_data(const Context &context) {
    ProgressFileData data;
    data.communication_id = std::string(context.comm_id.data, 9) + "_";
    data.communication_id += context.comm_id.num < 10 ? "0" : "";
    data.communication_id += std::to_string(context.comm_id.num);
    data.title_id = context.io ? context.io->title_id : std::string{};
    data.title_ids = context.trophy_title_ids;
    data.conf_version = context.conf_version;
    data.conf_meta_version = context.conf_meta_version;
    data.trophy_set_version = context.trophy_set_version;
    data.group_count = context.group_count;
    data.trophy_count = context.trophy_count;
    data.platinum_trophy_id = context.platinum_trophy_id;
    data.title_flags = context.title_flags;
    data.account_id = context.account_id;
    data.title_metadata_revision = context.title_metadata_revision;
    data.progress_revision = context.progress_revision;
    data.installed_secure_tick = context.installed_secure_tick;
    data.installed_local_tick = context.installed_local_tick;
    data.modified_secure_tick = context.modified_secure_tick;
    data.modified_local_tick = context.modified_local_tick;
    data.title_journal_sequence = context.title_journal_sequence;
    data.transaction_journal_sequence = context.transaction_journal_sequence;
    data.group_mask = context.group_mask;
    std::copy_n(context.trophy_progress, data.unlocked_mask.size(), data.unlocked_mask.begin());
    std::copy_n(context.trophy_availability, data.hidden_mask.size(), data.hidden_mask.begin());
    data.trophy_count_by_group = context.trophy_count_by_group;
    data.unlocked_local_ticks = context.unlocked_local_timestamps;
    data.unlocked_secure_ticks = context.unlocked_secure_timestamps;
    data.unlocked_flags = context.unlocked_flags;
    data.registration_flags = context.registration_flags;
    data.transaction_slot_flags = context.transaction_slot_flags;
    data.registration_slot_flags = context.registration_slot_flags;
    for (size_t i = 0; i < context.trophy_kinds.size(); ++i) {
        data.grades[i] = static_cast<int32_t>(context.trophy_kinds[i]);
        data.group_ids[i] = context.trophy_group_ids[i];
        data.platinum_ids[i] = context.platinum_trophy_links[i];
    }
    data.archive_sha1 = context.trophy_archive_sha1;
    data.server_tag = context.server_tag;
    return data;
}

static bool write_progress_file(Context &context, const std::string &path,
    const std::vector<uint8_t> &bytes, const char *operation) {
    const SceUID output = open_file(*context.io, path.c_str(),
        SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, context.vita_fs_path, operation);
    if (output < 0) {
        LOG_ERROR("Failed to open trophy progress file {}: {}", path, output);
        return false;
    }

    const int written = write_file(output, bytes.data(), static_cast<SceSize>(bytes.size()),
        *context.io, operation);
    const int closed = close_file(*context.io, output, operation);
    if (written != static_cast<int>(bytes.size()) || closed < 0) {
        LOG_ERROR("Failed to write trophy progress file {} (write={}, close={})", path, written, closed);
        return false;
    }
    return true;
}

bool Context::init_info_from_trp() {
    // Read the trophy config
    std::string tropcfg;
    if (!read_trophy_entry_to_buffer(trophy_file, "TROPCONF.SFM", tropcfg))
        return false;

    pugi::xml_document conf_file_doc;
    if (!conf_file_doc.load_string(tropcfg.c_str()))
        return false;

    const auto root = conf_file_doc.child("trophyconf");
    const auto conf_version = parse_trophy_version(root.attribute("version").as_string());
    const auto trophy_set_version = parse_trophy_version(root.child("trophyset-version").text().as_string());
    if (!root || !conf_version || !trophy_set_version
        || (*conf_version != 0x00010000 && *conf_version != 0x00010001)) {
        return false;
    }

    std::fill_n(trophy_progress, MAX_TROPHIES >> 5, 0);
    std::fill_n(trophy_availability, MAX_TROPHIES >> 5, 0);
    trophy_count_by_group.fill(0);
    trophy_group_ids.fill(-1);
    platinum_trophy_links.fill(-1);
    unlocked_local_timestamps.fill(0);
    unlocked_secure_timestamps.fill(0);
    unlocked_flags.fill(0);
    registration_flags = 0x8000;
    transaction_slot_flags.fill(0);
    registration_slot_flags = 2;
    trophy_kinds.fill(SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_UNKNOWN);
    group_mask = 0;
    this->conf_version = *conf_version;
    this->conf_meta_version = trophy_file.header_flags;
    this->trophy_set_version = *trophy_set_version;
    trophy_archive_sha1 = trophy_file.archive_sha1;
    title_flags = 0x211;
    title_metadata_revision = 0;
    progress_revision = 0;
    installed_secure_tick = 0;
    installed_local_tick = 0;
    modified_secure_tick = 0;
    modified_local_tick = 0;
    title_journal_sequence = 0;
    transaction_journal_sequence = 0;
    platinum_trophy_id = SCE_NP_TROPHY_INVALID_TROPHY_ID;
    group_count = 0;
    trophy_count = 0;

    const bool supports_groups = this->conf_version >= 0x00010001;
    // Get parental of all
    for (const auto node : root.children("group")) {
        const int group_id = node.attribute("id").as_int(-1);
        if (group_id < 0 || group_id >= static_cast<int>(MAX_GROUPS))
            return false;
        group_mask |= 1u << group_id;
        ++group_count;
    }

    for (const auto node : root.children("trophy")) {
        // Get ID
        const int id = node.attribute("id").as_int(-1);
        if (id < 0 || id >= static_cast<int>(MAX_TROPHIES))
            return false;

        const char type = node.attribute("ttype").as_string()[0];
        switch (type) {
        case 'P':
            trophy_kinds[id] = SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM;
            platinum_trophy_id = id;
            break;
        case 'G': trophy_kinds[id] = SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_GOLD; break;
        case 'S': trophy_kinds[id] = SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_SILVER; break;
        case 'B': trophy_kinds[id] = SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_BRONZE; break;
        default: return false;
        }

        // Set the bit
        if (std::string_view(node.attribute("hidden").as_string()) == "yes")
            SET_TROPHY_BIT(trophy_availability, id);

        const int group_id = supports_groups ? node.attribute("gid").as_int(-1) : -1;
        if (group_id < -1 || group_id >= static_cast<int>(MAX_GROUPS))
            return false;
        trophy_group_ids[id] = group_id;
        if (group_id >= 0) {
            group_mask |= 1u << group_id;
            ++trophy_count_by_group[static_cast<size_t>(group_id)];
        }

        const int platinum_link = node.attribute("pid").as_int(-1);
        if (platinum_link < -1 || platinum_link >= static_cast<int>(MAX_TROPHIES))
            return false;
        platinum_trophy_links[id] = platinum_link;
        ++trophy_count;
    }

    if (group_count == 0)
        trophy_count_by_group[0] = trophy_count;

    return trophy_count != 0;
}

bool Context::save_trophy_progress_file() {
    if (!io || trophy_progress_output_file_path.empty())
        return false;

    ProgressFileData data = make_progress_file_data(*this);
    data.title_metadata_revision = title_metadata_revision == 0
        ? std::max<uint64_t>(1, detail::current_trophy_tick())
        : title_metadata_revision;
    data.progress_revision = progress_revision == 0
        ? std::max<uint64_t>(1, detail::current_trophy_tick())
        : progress_revision;
    data.installed_secure_tick = installed_secure_tick == 0
        ? detail::current_trophy_tick()
        : installed_secure_tick;
    data.installed_local_tick = installed_local_tick == 0
        ? detail::current_trophy_tick()
        : installed_local_tick;
    data.modified_secure_tick = modified_secure_tick == 0
        ? detail::current_trophy_tick()
        : modified_secure_tick;
    data.modified_local_tick = modified_local_tick == 0
        ? detail::current_trophy_tick()
        : modified_local_tick;
    const auto next_journal_sequence = [](uint64_t current) {
        if (current == 0)
            return std::max<uint64_t>(1, detail::current_trophy_tick());
        return current > std::numeric_limits<uint64_t>::max() - 2 ? current : current + 2;
    };
    data.title_journal_sequence = next_journal_sequence(title_journal_sequence);
    data.transaction_journal_sequence = next_journal_sequence(transaction_journal_sequence);

    detail::TrophyMount trophy_mount(*io,
        detail::trophy_title_data_directory(vita_fs_path, io->user_id, data.communication_id),
        "trophy_dat0:", data.communication_id);
    if (!trophy_mount)
        return false;

    std::vector<uint8_t> title_file;
    std::vector<uint8_t> transaction_file;
    if (!encode_native_progress_files(data, title_file, transaction_file)) {
        LOG_ERROR("Failed to encode native trophy progress for {}", data.communication_id);
        return false;
    }

    const std::string title_path = trophy_progress_output_file_path + "TRPTITLE.DAT";
    const std::string transaction_path = trophy_progress_output_file_path + "TRPTRANS.DAT";
    // Open the file
    if (!write_progress_file(*this, title_path, title_file, "save_trophy_progress")
        || !write_progress_file(*this, transaction_path, transaction_file, "save_trophy_progress")) {
        return false;
    }
    title_metadata_revision = data.title_metadata_revision;
    progress_revision = data.progress_revision;
    installed_secure_tick = data.installed_secure_tick;
    installed_local_tick = data.installed_local_tick;
    modified_secure_tick = data.modified_secure_tick;
    modified_local_tick = data.modified_local_tick;
    title_journal_sequence = data.title_journal_sequence;
    transaction_journal_sequence = data.transaction_journal_sequence;
    if (!save_trophy_user_index_file()) {
        LOG_ERROR("Failed to update TRPUSER.DAT for {}", data.communication_id);
        return false;
    }
    return true;
}

bool Context::save_trophy_user_index_file() {
    if (!io || io->user_id.empty())
        return false;

    detail::TrophyMount trophy_mount(*io, detail::trophy_system_data_directory(vita_fs_path, io->user_id), "trophy_sys0:");
    if (!trophy_mount)
        return false;

    const std::string index_path = "trophy_sys0:/TRPUSER.DAT";

    std::vector<uint8_t> existing_file;
    int open_error = 0;
    if (!read_file_to_buffer(*io, index_path.c_str(), vita_fs_path, existing_file,
            "load_trophy_user_index", 4 * 1024 * 1024, &open_error, true)
        && open_error != SCE_ERROR_ERRNO_ENOENT) {
        LOG_ERROR("Failed to read TRPUSER.DAT {} (open error {})", index_path, open_error);
        return false;
    }

    std::vector<uint8_t> user_index_file;
    const ProgressFileData data = make_progress_file_data(*this);
    if (!encode_user_index_file(existing_file, data, user_index_file)) {
        LOG_ERROR("Failed to encode TRPUSER.DAT for {}", data.communication_id);
        return false;
    }
    return write_progress_file(*this, index_path, user_index_file, "save_trophy_user_index");
}

bool Context::remove_trophy_user_index_entry() {
    if (!io || io->user_id.empty())
        return false;

    detail::TrophyMount trophy_mount(*io, detail::trophy_system_data_directory(vita_fs_path, io->user_id), "trophy_sys0:");
    if (!trophy_mount)
        return false;

    const std::string index_path = "trophy_sys0:/TRPUSER.DAT";

    std::vector<uint8_t> existing_file;
    int open_error = 0;
    if (!read_file_to_buffer(*io, index_path.c_str(), vita_fs_path, existing_file,
            "remove_trophy_user_index_entry", 4 * 1024 * 1024, &open_error, true)) {
        if (open_error == SCE_ERROR_ERRNO_ENOENT)
            return true;
        LOG_ERROR("Failed to read TRPUSER.DAT {} (open error {})", index_path, open_error);
        return false;
    }

    std::vector<uint8_t> updated_file;
    const std::string communication_id = make_progress_file_data(*this).communication_id;
    if (!remove_user_index_file_entry(existing_file, communication_id, updated_file)) {
        LOG_ERROR("Failed to remove {} from TRPUSER.DAT", communication_id);
        return false;
    }
    return write_progress_file(*this, index_path, updated_file, "remove_trophy_user_index_entry");
}

bool Context::load_trophy_progress_file(const std::vector<uint8_t> &progress_file) {
    ProgressFileData data = make_progress_file_data(*this);
    // Check magic
    if (!decode_title_progress_file(progress_file, data) || data.trophy_count == 0)
        return false;
    trophy_title_ids = data.title_ids;

    const bool has_static_metadata = trophy_count != 0;
    if (!has_static_metadata) {
        // Read group count
        group_count = data.group_count;
        // Read trophy count
        trophy_count = data.trophy_count;
        // Read platinum trophy ID
        platinum_trophy_id = data.platinum_trophy_id;
        // Read trophy count by group
        trophy_count_by_group = data.trophy_count_by_group;
        group_mask = data.group_mask;
        conf_version = data.conf_version;
        conf_meta_version = data.conf_meta_version;
        trophy_set_version = data.trophy_set_version;
        title_flags = data.title_flags;
        trophy_group_ids = data.group_ids;
        platinum_trophy_links = data.platinum_ids;
        trophy_archive_sha1 = data.archive_sha1;
        std::copy(data.hidden_mask.begin(), data.hidden_mask.end(), trophy_availability);
    }

    const auto loaded_trophy_count = std::min(trophy_count, data.trophy_count);
    const bool metadata_matches = data.group_count == group_count
        && data.trophy_count == trophy_count
        && data.platinum_trophy_id == platinum_trophy_id
        && data.trophy_count_by_group == trophy_count_by_group;

    title_metadata_revision = data.title_metadata_revision;
    progress_revision = data.progress_revision;
    installed_secure_tick = data.installed_secure_tick;
    installed_local_tick = data.installed_local_tick;
    modified_secure_tick = data.modified_secure_tick;
    modified_local_tick = data.modified_local_tick;
    title_journal_sequence = data.title_journal_sequence;
    std::fill_n(trophy_progress, MAX_TROPHIES >> 5, 0);
    unlocked_local_timestamps.fill(0);
    unlocked_secure_timestamps.fill(0);
    for (uint32_t i = 0; i < loaded_trophy_count; ++i) {
        if (data.unlocked_mask[i >> 5] & (1u << (i & 31)))
            SET_TROPHY_BIT(trophy_progress, i);
    }
    // Read timestamps
    for (uint32_t i = 0; i < loaded_trophy_count; ++i) {
        unlocked_local_timestamps[i] = data.unlocked_local_ticks[i];
        unlocked_secure_timestamps[i] = data.unlocked_secure_ticks[i];
        unlocked_flags[i] = data.unlocked_flags[i];
    }
    bool trophy_types_match = true;
    // Read trophy type (shinyyyy!! *yes this is lord of the ring reference*)
    for (uint32_t i = 0; i < loaded_trophy_count; ++i) {
        if (has_static_metadata && data.grades[i] != static_cast<int32_t>(trophy_kinds[i])) {
            trophy_types_match = false;
            break;
        }
        if (!has_static_metadata)
            trophy_kinds[i] = static_cast<SceNpTrophyGrade>(data.grades[i]);
    }
    if (has_static_metadata && (!metadata_matches || !trophy_types_match)) {
        LOG_WARN("Trophy progress metadata for {} does not match the installed configuration; preserving local metadata",
            data.communication_id);
    }
    return true;
}

bool Context::load_legacy_trophy_progress_file(const std::vector<uint8_t> &progress_file,
    bool preserve_static_metadata) {
    ProgressFileData data = make_progress_file_data(*this);
    if (!decode_legacy_trophy_progress(progress_file, data))
        return false;

    if (preserve_static_metadata) {
        if (trophy_count == 0 || (conf_version != 0x00010000 && conf_version != 0x00010001)
            || data.trophy_count != trophy_count || data.group_count != group_count) {
            return false;
        }
    } else {
        group_count = data.group_count;
        trophy_count = data.trophy_count;
        platinum_trophy_id = data.platinum_trophy_id;
        trophy_count_by_group = data.trophy_count_by_group;
        if (group_count == 0)
            trophy_count_by_group[0] = trophy_count;
    }
    std::fill_n(trophy_progress, MAX_TROPHIES >> 5, 0);
    if (!preserve_static_metadata)
        std::copy(data.hidden_mask.begin(), data.hidden_mask.end(), trophy_availability);
    for (size_t i = 0; i < trophy_count; ++i) {
        if (data.unlocked_mask[i >> 5] & (1u << (i & 31)))
            SET_TROPHY_BIT(trophy_progress, i);
        unlocked_local_timestamps[i] = data.unlocked_local_ticks[i];
        unlocked_secure_timestamps[i] = data.unlocked_secure_ticks[i];
        unlocked_flags[i] = data.unlocked_flags[i];
        if (!preserve_static_metadata)
            trophy_kinds[i] = static_cast<SceNpTrophyGrade>(data.grades[i]);
    }
    return true;
}

bool Context::unlock_trophy(std::int32_t id, np::NpTrophyError *err, uint64_t unlocked_secure_tick,
    uint64_t unlocked_local_tick, const bool force_unlock) {
    if (id < 0 || id >= MAX_TROPHIES || trophy_kinds[id] == SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_UNKNOWN) {
        if (err) {
            *err = np::NpTrophyError::TROPHY_ID_INVALID;
        }

        return false;
    }

    if (trophy_kinds[id] == SceNpTrophyGrade::SCE_NP_TROPHY_GRADE_PLATINUM && !force_unlock) {
        if (err) {
            *err = np::NpTrophyError::TROPHY_PLATINUM_IS_UNBREAKABLE;
        }

        return false;
    }

    if (trophy_progress[id >> 5] & (1 << (id & 31))) {
        if (err) {
            *err = np::NpTrophyError::TROPHY_ALREADY_UNLOCKED;
        }

        return false;
    }

    SET_TROPHY_BIT(trophy_progress, id);
    unlocked_local_timestamps[id] = unlocked_local_tick;
    unlocked_secure_timestamps[id] = unlocked_secure_tick;
    unlocked_flags[id] = (account_id != 0 ? 0x2000u : 0x1000u) | 0x8000u;
    if (!save_trophy_progress_file()) {
        trophy_progress[id >> 5] &= ~(1u << (id & 31));
        unlocked_local_timestamps[id] = 0;
        unlocked_secure_timestamps[id] = 0;
        unlocked_flags[id] = 0;
        if (err)
            *err = np::NpTrophyError::TROPHY_PERSISTENCE_FAILED;
        return false;
    }

    if (err)
        *err = np::NpTrophyError::TROPHY_ERROR_NONE;

    return true;
}

bool Context::is_trophy_hidden(const uint32_t &trophy_index) {
    return trophy_availability[trophy_index >> 5] & (1 << (trophy_index & 31));
}

bool Context::is_trophy_unlocked(const uint32_t &trophy_index) const {
    return trophy_progress[trophy_index >> 5] & (1 << (trophy_index & 31));
}

uint32_t Context::get_progress_percentage(std::optional<int32_t> group_id) const {
    uint64_t earned_points = 0;
    uint64_t total_points = 0;
    for (uint32_t trophy_index = 0; trophy_index < trophy_count; ++trophy_index) {
        if (group_id && trophy_group_ids[trophy_index] != *group_id)
            continue;

        const uint32_t points = trophy_grade_points(trophy_kinds[trophy_index]);
        total_points += points;
        if (is_trophy_unlocked(trophy_index))
            earned_points += points;
    }
    return trophy_progress_percentage(earned_points, total_points);
}

int Context::total_trophy_unlocked() {
    int total = 0;

    for (int i = 0; i < (MAX_TROPHIES >> 5); i++) {
        if (trophy_progress[i] != 0) {
            if (trophy_progress[i] == 0xFFFFFFFF) {
                total += 32;
            } else {
                for (int j = 0; j < 32; j++) {
                    if (trophy_progress[i] & (1 << j)) {
                        total++;
                    }
                }
            }
        }
    }

    return total;
}

bool Context::get_trophy_details(const int32_t id, std::string &name, std::string &detail) {
    if (id < 0 || id >= MAX_TROPHIES) {
        return false;
    }

    if (trophy_detail_xml.empty()) {
        const std::string fname = fmt::format("TROP_{:0>2d}.SFM", lang);

        if (!read_trophy_entry_to_buffer(trophy_file, fname.c_str(), trophy_detail_xml)) {
            if (!read_trophy_entry_to_buffer(trophy_file, "TROP.SFM", trophy_detail_xml)) {
                return false;
            }
        }
    }

    // Parse it
    pugi::xml_document doc;
    const auto result = doc.load_string(trophy_detail_xml.c_str());

    if (!result) {
        return false;
    }

    // Try to find the description for the id
    for (const auto &trop : doc.child("trophyconf")) {
        if ((trop.name() == std::string("trophy")) && (trop.attribute("id").as_uint() == id)) {
            name = trop.child("name").text().as_string();
            detail = trop.child("detail").text().as_string();

            break;
        }
    }

    return !name.empty() && !detail.empty();
}

bool Context::get_trophy_set(std::string &name, std::string &detail) {
    if (trophy_detail_xml.empty()) {
        const std::string fname = fmt::format("TROP_{:0>2d}.SFM", lang);

        if (!read_trophy_entry_to_buffer(trophy_file, fname.c_str(), trophy_detail_xml)) {
            if (!read_trophy_entry_to_buffer(trophy_file, "TROP.SFM", trophy_detail_xml)) {
                return false;
            }
        }
    }

    // Parse it
    pugi::xml_document doc;
    const auto result = doc.load_string(trophy_detail_xml.c_str());

    if (!result) {
        return false;
    }

    const auto trophy_conf = doc.child("trophyconf");
    name = trophy_conf.child("title-name").text().as_string();
    detail = trophy_conf.child("title-detail").text().as_string();

    return !name.empty() && !detail.empty();
}

int Context::install_trophy_conf(IOState *io, const fs::path &vita_fs_path, const std::string &np_com_id) {
    const auto ur0_conf_path = device::construct_normalized_path(VitaIoDevice::ur0,
        "user/" + io->user_id + "/trophy/conf/" + np_com_id + "/");
    const auto ux0_conf_path = device::construct_normalized_path(VitaIoDevice::ux0,
        "user/" + io->user_id + "/trophy/conf/" + np_com_id + "/");
    const auto ur0_result = create_dir(*io, ur0_conf_path.c_str(), 0, vita_fs_path, "create_trophy_context", true);
    if (ur0_result < 0)
        return ur0_result;
    const auto ux0_result = create_dir(*io, ux0_conf_path.c_str(), 0, vita_fs_path, "create_trophy_context", true);
    if (ux0_result < 0)
        return ux0_result;

    for (const auto &file : trophy_file.entries) {
        const std::string_view filename(file.filename);
        if (filename == "TRPPARAM.INI" || filename == "TROPCONF.SFM")
            continue;
        const bool trophy_icon = filename.size() == 11 && filename.starts_with("TROP")
            && std::all_of(filename.begin() + 4, filename.begin() + 7,
                [](char digit) { return digit >= '0' && digit <= '9'; })
            && filename.substr(7) == ".PNG";
        const auto target = trophy_icon ? VitaIoDevice::ux0 : VitaIoDevice::ur0;

        std::vector<uint8_t> buf(static_cast<size_t>(file.size));
        uint32_t size = static_cast<uint32_t>(file.size);
        if (copy_file_data_from_trophy_file(file.filename.c_str(), buf.data(), &size) < 0)
            return -1;

        const auto &conf_path = target == VitaIoDevice::ur0 ? ur0_conf_path : ux0_conf_path;
        const auto trophy_conf_file = conf_path + file.filename;
        if (!write_progress_file(*this, trophy_conf_file, buf, "install_trophy_context"))
            return -1;
    }

    const std::string app_version = fmt::format("{}.{}", trophy_set_version >> 16, trophy_set_version & 0xFFFF);
    const std::string parameter_contents = fmt::format(
        "TROPSYSVER=1.0\r\nNPCOMMID={}\r\nTROPAPPVER={}\r\nLANG={}\r\n", np_com_id, app_version, lang);
    std::vector<uint8_t> parameter_data{ 0xEF, 0xBB, 0xBF };
    parameter_data.insert(parameter_data.end(), parameter_contents.begin(), parameter_contents.end());
    if (!write_progress_file(*this, ur0_conf_path + "TRPPARAM.INI", parameter_data, "install_trophy_context")
        || !write_progress_file(*this, ux0_conf_path + "TRPPARAM.INI", parameter_data, "install_trophy_context")) {
        return -1;
    }

    return 0;
}

} // namespace np::trophy

np::trophy::ContextHandle create_trophy_context(NpTrophyState &state, IOState *io, const fs::path &vita_fs_path,
    const np::CommunicationID &comm_id, const std::array<uint8_t, 160> &comm_sign,
    uint64_t account_id, const std::uint32_t lang, np::NpTrophyError *error) {
    if (error)
        *error = np::NpTrophyError::TROPHY_ERROR_NONE;

#define TROPHY_RET_ERROR(err)            \
    if (error)                           \
        *error = np::NpTrophyError::err; \
    return np::trophy::INVALID_CONTEXT_HANDLE

    // Check if a context has already been created for this communication ID
    for (const auto &context : state.contexts) {
        if (context.valid && context.comm_id == comm_id) {
            TROPHY_RET_ERROR(TROPHY_CONTEXT_EXIST);
        }
    }

    // Initialize the stream
    const auto unique_trophy_folder = fmt::format("{}_{:0>2d}/", std::string(comm_id.data, 9), comm_id.num);
    const auto trophy_file_path = device::construct_normalized_path(VitaIoDevice::app0, "sce_sys/trophy/" + unique_trophy_folder + "TROPHY.TRP");

    // Try to open the file
    const SceUID trophy_file = open_file(*io, trophy_file_path.c_str(), SCE_O_RDONLY, vita_fs_path, "create_trophy_context");
    if (trophy_file < 0) {
        TROPHY_RET_ERROR(TROPHY_CONTEXT_FILE_NON_EXIST);
    }

    if (io->user_id.empty()) {
        close_file(*io, trophy_file, "create_trophy_context");
        TROPHY_RET_ERROR(TROPHY_PERSISTENCE_FAILED);
    }
    const std::string title_id = unique_trophy_folder.substr(0, unique_trophy_folder.size() - 1);

    // Try to open the trophy save file. The context will automatically took the default profile to perform trophy
    // operations on.
    np::trophy::detail::TrophyMount trophy_mount(*io,
        np::trophy::detail::trophy_title_data_directory(vita_fs_path, io->user_id, title_id), "trophy_dat0:", title_id);
    if (!trophy_mount) {
        close_file(*io, trophy_file, "create_trophy_context");
        TROPHY_RET_ERROR(TROPHY_PERSISTENCE_FAILED);
    }

    const std::string data_directory = "trophy_dat0:/";
    const std::string legacy_data_directory = "ux0:user/" + io->user_id + "/trophy/data/" + unique_trophy_folder;
    const std::string title_path = data_directory + "TRPTITLE.DAT";
    const std::string transaction_path = data_directory + "TRPTRANS.DAT";
    const std::string legacy_path = legacy_data_directory + "TROPUSR.DAT";
    const std::string legacy_title_path = legacy_data_directory + "TRPTITLE.DAT";
    const std::string legacy_transaction_path = legacy_data_directory + "TRPTRANS.DAT";

    np::trophy::Context *new_context = nullptr;

    // Yesss, we can now go fully creative
    // Check for free slot first
    for (auto &context : state.contexts) {
        if (!context.valid) {
            const auto id = context.id;
            context = np::trophy::Context(comm_id, io, trophy_file, data_directory);
            context.id = id;
            new_context = &context;
            break;
        }
    }

    if (!new_context) {
        // Yikes. Create new one.
        state.contexts.emplace_back(comm_id, io, trophy_file, data_directory);
        state.contexts.back().id = static_cast<np::trophy::ContextHandle>(state.contexts.size());
        new_context = &state.contexts.back();
    }

    new_context->vita_fs_path = vita_fs_path;
    new_context->lang = lang;
    new_context->server_tag = comm_sign;
    new_context->account_id = account_id;
    if (!new_context->trophy_file.header_parse()) {
        destroy_trophy_context(state, new_context->id);
        TROPHY_RET_ERROR(TROPHY_INVALID_TRP);
    }

    if (!new_context->init_info_from_trp()
        || new_context->install_trophy_conf(io, vita_fs_path, title_id) < 0) {
        destroy_trophy_context(state, new_context->id);
        TROPHY_RET_ERROR(TROPHY_INVALID_TRP);
    }

    bool title_exists = false;
    bool transaction_exists = false;
    bool legacy_exists = false;
    bool legacy_title_exists = false;
    bool legacy_transaction_exists = false;
    std::vector<uint8_t> title_data;
    std::vector<uint8_t> transaction_data;
    std::vector<uint8_t> legacy_data;
    std::vector<uint8_t> legacy_title_data;
    std::vector<uint8_t> legacy_transaction_data;
    auto read_progress_file = [&](const std::string &path, std::vector<uint8_t> &bytes,
                                  bool &exists, size_t max_size = 4 * 1024 * 1024) {
        int open_error = 0;
        const bool read = read_file_to_buffer(*io, path.c_str(), vita_fs_path, bytes,
            "load_trophy_progress", max_size, &open_error, true);
        exists = read;
        if (!read && open_error != SCE_ERROR_ERRNO_ENOENT) {
            LOG_ERROR("Failed to read existing trophy progress file {} (open error {})", path, open_error);
            return false;
        }
        return true;
    };

    if (!read_progress_file(title_path, title_data, title_exists)
        || !read_progress_file(transaction_path, transaction_data, transaction_exists)
        || !read_progress_file(legacy_path, legacy_data, legacy_exists)
        || !read_progress_file(legacy_title_path, legacy_title_data, legacy_title_exists)
        || !read_progress_file(legacy_transaction_path, legacy_transaction_data, legacy_transaction_exists)) {
        destroy_trophy_context(state, new_context->id);
        TROPHY_RET_ERROR(TROPHY_PERSISTENCE_FAILED);
    }

    bool native_title_loaded = false;
    const bool title_source_exists = title_exists || legacy_title_exists;
    if (title_source_exists) {
        const auto &title_source_data = title_exists ? title_data : legacy_title_data;
        native_title_loaded = new_context->load_trophy_progress_file(title_source_data);
        if (!native_title_loaded)
            LOG_WARN("Ignoring invalid TRPTITLE.DAT for {}", title_exists ? title_path : legacy_title_path);
    }

    if (!native_title_loaded && legacy_exists) {
        if (!new_context->load_legacy_trophy_progress_file(legacy_data, true)
            || !new_context->save_trophy_progress_file()) {
            destroy_trophy_context(state, new_context->id);
            TROPHY_RET_ERROR(TROPHY_PERSISTENCE_FAILED);
        }
        if (remove_file(*io, legacy_path.c_str(), vita_fs_path, "migrate_trophy_progress") < 0)
            LOG_WARN("Migrated trophy progress but could not remove legacy file {}", legacy_path);
    } else if (native_title_loaded) {
        bool transaction_valid = false;
        if (transaction_exists || legacy_transaction_exists) {
            const auto &transaction_source_data = transaction_exists ? transaction_data : legacy_transaction_data;
            np::trophy::ProgressFileData transaction_state = make_progress_file_data(*new_context);
            transaction_valid = np::trophy::validate_transaction_progress_file(transaction_source_data,
                make_progress_file_data(*new_context).communication_id,
                &new_context->transaction_journal_sequence, &transaction_state);
            if (transaction_valid) {
                new_context->registration_flags = transaction_state.registration_flags;
                new_context->registration_slot_flags = transaction_state.registration_slot_flags;
                new_context->transaction_slot_flags = transaction_state.transaction_slot_flags;
                for (uint32_t i = 0; i < new_context->trophy_count; ++i) {
                    if (transaction_state.unlocked_flags[i] != 0)
                        new_context->unlocked_flags[i] = transaction_state.unlocked_flags[i];
                }
            }
        }
        if ((!transaction_valid || !title_exists || !transaction_exists
                || new_context->title_journal_sequence == 0 || new_context->transaction_journal_sequence == 0)
            && !new_context->save_trophy_progress_file()) {
            destroy_trophy_context(state, new_context->id);
            TROPHY_RET_ERROR(TROPHY_PERSISTENCE_FAILED);
        }
        if (legacy_exists
            && remove_file(*io, legacy_path.c_str(), vita_fs_path, "migrate_trophy_progress") < 0) {
            LOG_WARN("Native trophy progress is valid but legacy file {} remains", legacy_path);
        }
        if (transaction_valid && !new_context->save_trophy_user_index_file()) {
            LOG_ERROR("Failed to update TRPUSER.DAT for {}", make_progress_file_data(*new_context).communication_id);
            destroy_trophy_context(state, new_context->id);
            TROPHY_RET_ERROR(TROPHY_PERSISTENCE_FAILED);
        }
        if (legacy_title_exists
            && remove_file(*io, legacy_title_path.c_str(), vita_fs_path, "migrate_trophy_progress") < 0)
            LOG_WARN("Migrated native title data but could not remove old file {}", legacy_title_path);
        if (legacy_transaction_exists
            && remove_file(*io, legacy_transaction_path.c_str(), vita_fs_path, "migrate_trophy_progress") < 0)
            LOG_WARN("Migrated native transaction data but could not remove old file {}", legacy_transaction_path);
    } else if (title_exists || transaction_exists || legacy_title_exists || legacy_transaction_exists) {
        destroy_trophy_context(state, new_context->id);
        TROPHY_RET_ERROR(TROPHY_PERSISTENCE_FAILED);
    } else if (!new_context->save_trophy_progress_file()) {
        destroy_trophy_context(state, new_context->id);
        TROPHY_RET_ERROR(TROPHY_PERSISTENCE_FAILED);
    }

#undef TROPHY_RET_ERROR

    return new_context->id;
}

np::trophy::Context *get_trophy_context(NpTrophyState &state, const np::trophy::ContextHandle handle) {
    if (handle <= 0 || handle > static_cast<np::trophy::ContextHandle>(state.contexts.size()) || !state.contexts[handle - 1].valid) {
        return nullptr;
    }

    return &state.contexts[handle - 1];
}

bool destroy_trophy_context(NpTrophyState &state, const np::trophy::ContextHandle handle) {
    if (handle <= 0 || handle > static_cast<np::trophy::ContextHandle>(state.contexts.size())) {
        return false;
    }

    if (!state.contexts[handle - 1].valid) {
        return false;
    }

    close_file(*state.contexts[handle - 1].io, state.contexts[handle - 1].trophy_file_stream, "destroy_trophy_context");
    state.contexts[handle - 1].valid = false;

    return true;
}

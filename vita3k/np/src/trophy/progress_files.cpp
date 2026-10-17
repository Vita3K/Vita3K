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

#include <np/trophy/progress_files.h>

#include <rtc/rtc.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <iterator>
#include <limits>
#include <optional>
#include <string_view>
#include <unordered_set>

namespace np::trophy {

uint64_t detail::current_trophy_tick() {
    static const uint64_t base_tick = rtc_base_ticks();
    return rtc_get_ticks(base_tick);
}

constexpr uint32_t kTitleMagic = 0x17E69B72;
constexpr uint32_t kTransactionMagic = 0x3E318FBA;
constexpr uint32_t kUserIndexMagic = 0x7F159936;
constexpr uint32_t kRecordFileVersion = 0x00010000;
constexpr uint32_t kTitleFileVersion = 0x00010000;
constexpr uint32_t kTransactionFileVersion = 0x00010001;
constexpr uint32_t kFormatFlagsV1 = 0x00010000;
constexpr uint32_t kTransactionCapacity = 144;
constexpr size_t kFileHeaderSize = 48;
constexpr size_t kSectionHeaderSize = 32;
constexpr size_t kRecordHeaderSize = 16;
constexpr uint64_t kUnixEpochTicks = 62135596800000000ULL;
constexpr uint64_t kTicksPerSecond = 1000000ULL;
constexpr size_t kLegacyGroupCount = 16;
constexpr size_t kLegacySize = 1648;
constexpr size_t kUserIndexEntrySize = 224;
constexpr uint32_t kUserIndexSummarySectionSize = 96;

struct SectionSpec {
    uint32_t id;
    uint32_t record_size;
    std::vector<std::vector<uint8_t>> records;
};

struct SectionView {
    uint32_t id;
    uint32_t record_size;
    uint32_t record_count;
    uint64_t offset;
};

struct FileHeaderRecord {
    uint32_t format_version;
    uint32_t format_flags;
    uint8_t reserved[40];
};

struct JournalRecord {
    uint32_t state;
    uint32_t flags;
    uint64_t sequence;
    uint64_t commit_secure_tick;
    uint64_t commit_local_tick;
    uint64_t account_id;
    uint8_t reserved_mid[8];
    uint8_t open_ps_id[16];
    uint8_t reserved_tail[32];
};

struct TransHeaderRecord {
    char communication_id[16];
    uint32_t slot_capacity;
    uint32_t used_count;
    uint32_t synced_count;
    uint32_t deferred_count;
    uint8_t server_tag[256];
    uint8_t reserved_tail[32];
};

struct TransRegisterBody {
    uint64_t secure_tick;
    uint64_t local_tick;
    uint32_t register_flags;
    uint8_t reserved[108];
};

struct TransUnlockBody {
    uint32_t trophy_id;
    uint32_t grade;
    uint32_t unlock_flags;
    uint32_t reserved_header;
    uint64_t secure_tick;
    uint64_t local_tick;
    uint8_t reserved[96];
};

union TransSlotBody {
    TransRegisterBody registration;
    TransUnlockBody unlock;
    uint8_t raw[128];
};

struct TransSlotRecord {
    uint32_t slot_index;
    uint32_t transaction_type;
    uint32_t flags;
    uint32_t reserved_header[5];
    TransSlotBody body;
};

struct TitleConfMetaRecord {
    uint32_t source_type;
    uint32_t conf_kind;
    uint32_t reserved_header[2];
    uint8_t archive_sha1[20];
    uint32_t conf_version;
    uint8_t reserved_tail[40];
};

struct TitleIdRecord {
    uint8_t title_id[16];
    uint8_t reserved_tail[32];
};

struct TitleStaticMetaRecord {
    char communication_id[16];
    uint64_t title_metadata_revision;
    uint8_t reserved_header[8];
    uint32_t conf_version;
    uint32_t trophy_set_version;
    uint32_t title_flags;
    uint32_t reserved_mid;
    uint8_t all_mask_packed[32];
    uint8_t hidden_mask_packed[32];
    uint8_t platinum_mask_packed[32];
    uint8_t gold_mask_packed[32];
    uint8_t silver_mask_packed[32];
    uint8_t bronze_mask_packed[32];
    uint8_t group_mask_packed[16];
    uint8_t reserved_tail[32];
};

struct TitleGroupMetaRecord {
    uint32_t group_id;
    uint32_t reserved_header[3];
    uint8_t trophy_mask_packed[32];
    uint8_t reserved_tail[32];
};

struct TitleTrophyMetaRecord {
    uint32_t trophy_id;
    uint32_t grade;
    uint32_t hidden;
    uint32_t reserved_header;
    uint32_t platinum_link_id;
    uint32_t group_id;
    uint32_t reserved_mid[2];
    uint8_t platinum_requirements_packed[32];
    uint8_t reserved_tail[32];
};

struct TitleProgressRecord {
    uint64_t revision;
    uint64_t reserved_header;
    uint64_t installed_secure_tick;
    uint64_t installed_local_tick;
    uint64_t modified_secure_tick;
    uint64_t modified_local_tick;
    uint64_t unlocked_secure_tick;
    uint64_t unlocked_local_tick;
    uint64_t synced_secure_tick;
    uint64_t synced_local_tick;
    uint64_t server_timestamp;
    uint32_t deferred_count;
    uint32_t reserved_mid;
    uint8_t unlocked_mask_packed[32];
    uint8_t reserved_tail[32];
};

struct TitleGroupProgressRecord {
    uint32_t group_id;
    uint32_t reserved_header[3];
    uint64_t unlocked_secure_tick;
    uint64_t unlocked_local_tick;
    uint8_t unlocked_mask_packed[32];
    uint8_t reserved_tail[32];
};

struct TitleTrophyUnlockRecord {
    uint32_t trophy_id;
    uint32_t state;
    uint32_t flags;
    uint32_t reserved_header;
    uint64_t unlocked_secure_tick;
    uint64_t unlocked_local_tick;
    uint8_t reserved_tail[48];
};

struct UserIndexFlagsRecord {
    uint32_t flags;
    uint8_t reserved_tail[44];
};

struct UserIndexSummaryRecord {
    uint64_t last_attempt_secure_tick;
    uint64_t last_attempt_local_tick;
    uint64_t last_success_secure_tick;
    uint64_t last_success_local_tick;
    uint32_t total_titles;
    uint32_t installed_titles;
    uint32_t reserved_mid[2];
    uint32_t pending_upload_titles;
    uint32_t deferred_upload_titles;
    uint8_t reserved_tail[24];
};

struct UserIndexEntryRecord {
    char communication_id[16];
    uint32_t active_flag;
    uint32_t reserved_header[3];
    uint32_t conf_source_type;
    uint32_t reserved_conf[3];
    uint8_t conf_sha1[20];
    uint32_t conf_version;
    uint32_t reserved_meta[2];
    uint32_t trophy_set_version;
    uint32_t title_flags;
    uint32_t reserved_set_version[2];
    uint64_t title_metadata_revision;
    uint32_t reserved_journal[2];
    uint32_t title_journal_state;
    uint32_t title_journal_flags;
    uint64_t title_journal_sequence;
    uint64_t progress_revision;
    uint64_t reserved_revision;
    uint64_t last_unlocked_secure_tick;
    uint64_t last_unlocked_local_tick;
    uint32_t transaction_journal_state;
    uint32_t transaction_journal_flags;
    uint64_t transaction_journal_sequence;
    uint32_t pending_upload_count;
    uint32_t deferred_upload_count;
    uint8_t reserved_tail[40];
};

static_assert(sizeof(FileHeaderRecord) == 48);
static_assert(sizeof(JournalRecord) == 96);
static_assert(sizeof(TransHeaderRecord) == 320);
static_assert(sizeof(TransSlotRecord) == 160);
static_assert(sizeof(TitleConfMetaRecord) == 80);
static_assert(sizeof(TitleIdRecord) == 48);
static_assert(sizeof(TitleStaticMetaRecord) == 288);
static_assert(sizeof(TitleGroupMetaRecord) == 80);
static_assert(sizeof(TitleTrophyMetaRecord) == 96);
static_assert(sizeof(TitleProgressRecord) == 160);
static_assert(sizeof(TitleGroupProgressRecord) == 96);
static_assert(sizeof(TitleTrophyUnlockRecord) == 80);
static_assert(sizeof(UserIndexFlagsRecord) == 48);
static_assert(sizeof(UserIndexSummaryRecord) == 80);
static_assert(sizeof(UserIndexEntryRecord) == kUserIndexEntrySize);
static_assert(offsetof(TitleStaticMetaRecord, title_metadata_revision) == 16);
static_assert(offsetof(TitleStaticMetaRecord, conf_version) == 32);
static_assert(offsetof(TitleStaticMetaRecord, trophy_set_version) == 36);
static_assert(offsetof(TitleStaticMetaRecord, title_flags) == 40);
static_assert(offsetof(JournalRecord, sequence) == 8);
static_assert(offsetof(JournalRecord, commit_secure_tick) == 16);
static_assert(offsetof(JournalRecord, commit_local_tick) == 24);
static_assert(offsetof(JournalRecord, open_ps_id) == 48);
static_assert(offsetof(TransHeaderRecord, slot_capacity) == 16);
static_assert(offsetof(TransHeaderRecord, used_count) == 20);
static_assert(offsetof(TransHeaderRecord, synced_count) == 24);
static_assert(offsetof(TransHeaderRecord, deferred_count) == 28);
static_assert(offsetof(TransHeaderRecord, server_tag) == 32);
static_assert(offsetof(TransHeaderRecord, reserved_tail) == 288);
static_assert(offsetof(TransSlotRecord, body) + offsetof(TransRegisterBody, secure_tick) == 32);
static_assert(offsetof(TransSlotRecord, body) + offsetof(TransRegisterBody, local_tick) == 40);
static_assert(offsetof(TransSlotRecord, body) + offsetof(TransUnlockBody, secure_tick) == 48);
static_assert(offsetof(TransSlotRecord, body) + offsetof(TransUnlockBody, local_tick) == 56);
static_assert(offsetof(TitleProgressRecord, unlocked_secure_tick) == 48);
static_assert(offsetof(TitleProgressRecord, unlocked_local_tick) == 56);
static_assert(offsetof(TitleGroupProgressRecord, unlocked_secure_tick) == 16);
static_assert(offsetof(TitleGroupProgressRecord, unlocked_local_tick) == 24);
static_assert(offsetof(TitleTrophyUnlockRecord, unlocked_secure_tick) == 16);
static_assert(offsetof(TitleTrophyUnlockRecord, unlocked_local_tick) == 24);
static_assert(offsetof(UserIndexSummaryRecord, total_titles) == 32);
static_assert(offsetof(UserIndexSummaryRecord, installed_titles) == 36);
static_assert(offsetof(UserIndexSummaryRecord, pending_upload_titles) == 48);
static_assert(offsetof(UserIndexSummaryRecord, deferred_upload_titles) == 52);
static_assert(offsetof(UserIndexEntryRecord, active_flag) == 16);
static_assert(offsetof(UserIndexEntryRecord, conf_source_type) == 32);
static_assert(offsetof(UserIndexEntryRecord, conf_sha1) == 48);
static_assert(offsetof(UserIndexEntryRecord, conf_version) == 68);
static_assert(offsetof(UserIndexEntryRecord, trophy_set_version) == 80);
static_assert(offsetof(UserIndexEntryRecord, title_flags) == 84);
static_assert(offsetof(UserIndexEntryRecord, title_metadata_revision) == 96);
static_assert(offsetof(UserIndexEntryRecord, title_journal_state) == 112);
static_assert(offsetof(UserIndexEntryRecord, title_journal_sequence) == 120);
static_assert(offsetof(UserIndexEntryRecord, progress_revision) == 128);
static_assert(offsetof(UserIndexEntryRecord, last_unlocked_secure_tick) == 144);
static_assert(offsetof(UserIndexEntryRecord, last_unlocked_local_tick) == 152);
static_assert(offsetof(UserIndexEntryRecord, transaction_journal_state) == 160);
static_assert(offsetof(UserIndexEntryRecord, transaction_journal_sequence) == 168);
static_assert(offsetof(UserIndexEntryRecord, pending_upload_count) == 176);
static_assert(offsetof(UserIndexEntryRecord, deferred_upload_count) == 180);

static uint32_t read_be32(std::span<const uint8_t> bytes, size_t offset) {
    return (static_cast<uint32_t>(bytes[offset]) << 24)
        | (static_cast<uint32_t>(bytes[offset + 1]) << 16)
        | (static_cast<uint32_t>(bytes[offset + 2]) << 8)
        | static_cast<uint32_t>(bytes[offset + 3]);
}

static uint64_t read_be64(std::span<const uint8_t> bytes, size_t offset) {
    return (static_cast<uint64_t>(read_be32(bytes, offset)) << 32)
        | read_be32(bytes, offset + 4);
}

static uint32_t read_le32(std::span<const uint8_t> bytes, size_t offset) {
    return static_cast<uint32_t>(bytes[offset])
        | (static_cast<uint32_t>(bytes[offset + 1]) << 8)
        | (static_cast<uint32_t>(bytes[offset + 2]) << 16)
        | (static_cast<uint32_t>(bytes[offset + 3]) << 24);
}

static uint64_t read_le64(std::span<const uint8_t> bytes, size_t offset) {
    return static_cast<uint64_t>(read_le32(bytes, offset))
        | (static_cast<uint64_t>(read_le32(bytes, offset + 4)) << 32);
}

static void write_be32(std::vector<uint8_t> &bytes, size_t offset, uint32_t value) {
    bytes[offset] = static_cast<uint8_t>(value >> 24);
    bytes[offset + 1] = static_cast<uint8_t>(value >> 16);
    bytes[offset + 2] = static_cast<uint8_t>(value >> 8);
    bytes[offset + 3] = static_cast<uint8_t>(value);
}

static void write_be64(std::vector<uint8_t> &bytes, size_t offset, uint64_t value) {
    write_be32(bytes, offset, static_cast<uint32_t>(value >> 32));
    write_be32(bytes, offset + 4, static_cast<uint32_t>(value));
}

static size_t record_padding(uint32_t record_size) {
    return (16 - ((record_size + kRecordHeaderSize) & 15)) & 15;
}

static bool parse_record_file(std::span<const uint8_t> bytes, uint32_t expected_magic,
    std::vector<SectionView> &sections) {
    if (bytes.size() < kFileHeaderSize || read_be32(bytes, 0) != expected_magic
        || read_be32(bytes, 4) != kRecordFileVersion) {
        return false;
    }

    const uint32_t count = read_be32(bytes, 8);
    if (count < 2 || count > 32
        || count > (bytes.size() - kFileHeaderSize) / kSectionHeaderSize) {
        return false;
    }

    const size_t table_end = kFileHeaderSize + static_cast<size_t>(count) * kSectionHeaderSize;
    sections.clear();
    sections.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t offset = kFileHeaderSize + static_cast<size_t>(i) * kSectionHeaderSize;
        SectionView section{
            read_be32(bytes, offset),
            read_be32(bytes, offset + 4),
            read_be32(bytes, offset + 12),
            read_be64(bytes, offset + 16)
        };
        if (section.record_size == 0 || section.offset < table_end || section.offset > bytes.size())
            return false;

        const uint64_t stride = section.record_size + kRecordHeaderSize + record_padding(section.record_size);
        if (section.record_count > (bytes.size() - section.offset) / stride)
            return false;
        if (std::ranges::any_of(sections, [&section](const SectionView &existing) {
                return existing.id == section.id;
            })) {
            return false;
        }
        sections.push_back(section);
    }

    return true;
}

static const SectionView *find_section(const std::vector<SectionView> &sections, uint32_t id) {
    const auto it = std::ranges::find_if(sections, [id](const SectionView &section) {
        return section.id == id;
    });
    return it == sections.end() ? nullptr : &*it;
}

static std::optional<std::span<const uint8_t>> record_payload(std::span<const uint8_t> bytes,
    const SectionView &section, uint32_t index) {
    if (index >= section.record_count)
        return std::nullopt;

    const size_t stride = section.record_size + kRecordHeaderSize + record_padding(section.record_size);
    const size_t offset = static_cast<size_t>(section.offset) + static_cast<size_t>(stride) * index;
    if (offset > bytes.size() || bytes.size() - offset < kRecordHeaderSize + section.record_size
        || read_be32(bytes, offset) != section.id
        || read_be32(bytes, offset + 4) != section.record_size) {
        return std::nullopt;
    }
    return bytes.subspan(offset + kRecordHeaderSize, section.record_size);
}

static void write_bitset(std::vector<uint8_t> &record, size_t offset,
    const std::array<uint32_t, 4> &bits) {
    for (size_t bit = 0; bit < 128; ++bit) {
        if ((bits[bit >> 5] & (1u << (bit & 31))) != 0)
            record[offset + bit / 8] |= static_cast<uint8_t>(1u << (bit % 8));
    }
}

static std::array<uint32_t, 4> read_bitset(std::span<const uint8_t> bytes, size_t offset) {
    std::array<uint32_t, 4> bits{};
    for (size_t bit = 0; bit < 128; ++bit) {
        if ((bytes[offset + bit / 8] & (1u << (bit % 8))) != 0)
            bits[bit >> 5] |= 1u << (bit & 31);
    }
    return bits;
}

static bool bit_is_set(const std::array<uint32_t, 4> &bits, size_t bit) {
    return (bits[bit >> 5] & (1u << (bit & 31))) != 0;
}

struct TrophyTicks {
    uint64_t secure = 0;
    uint64_t local = 0;
};

static TrophyTicks latest_unlocked_ticks(const ProgressFileData &data) {
    TrophyTicks ticks;
    for (uint32_t trophy = 0; trophy < data.trophy_count; ++trophy) {
        if (!bit_is_set(data.unlocked_mask, trophy))
            continue;

        const uint64_t secure = data.unlocked_secure_ticks[trophy];
        const uint64_t local = data.unlocked_local_ticks[trophy];
        if (secure > ticks.secure || (secure == ticks.secure && local > ticks.local))
            ticks = { secure, local };
    }
    return ticks;
}

static TrophyTicks title_snapshot_ticks(const ProgressFileData &data) {
    TrophyTicks ticks = latest_unlocked_ticks(data);
    ticks.secure = std::max(ticks.secure, data.modified_secure_tick);
    ticks.local = std::max(ticks.local, data.modified_local_tick);
    if (ticks.secure == 0)
        ticks.secure = data.synced_secure_tick;
    if (ticks.local == 0)
        ticks.local = data.synced_local_tick;
    return ticks;
}

static uint32_t encode_group_wire_id(int32_t group_id) {
    if (group_id == -1)
        return 0xFFFFFFFFu;
    if (group_id < 0)
        return 0xFFFFFFFEu;
    return static_cast<uint32_t>(group_id);
}

static bool decode_title_progress_record(std::span<const uint8_t> disk, TitleProgressRecord &host);
static bool decode_journal_record(std::span<const uint8_t> disk, JournalRecord &host);

static bool decode_title_unlock_record(std::span<const uint8_t> record, uint32_t &trophy_id,
    bool &unlocked, uint32_t &flags, uint64_t &secure_tick, uint64_t &local_tick) {
    if (record.size() < offsetof(TitleTrophyUnlockRecord, unlocked_local_tick) + sizeof(uint64_t))
        return false;

    trophy_id = read_be32(record, offsetof(TitleTrophyUnlockRecord, trophy_id));
    unlocked = read_be32(record, offsetof(TitleTrophyUnlockRecord, state)) != 0;
    flags = unlocked ? read_be32(record, offsetof(TitleTrophyUnlockRecord, flags)) : 0;
    secure_tick = unlocked ? read_be64(record, offsetof(TitleTrophyUnlockRecord, unlocked_secure_tick)) : 0;
    local_tick = unlocked ? read_be64(record, offsetof(TitleTrophyUnlockRecord, unlocked_local_tick)) : 0;
    return true;
}

static bool parse_title_file(std::span<const uint8_t> bytes, std::string_view expected_comm_id,
    ProgressFileData *out_data) {
    std::vector<SectionView> sections;
    if (!parse_record_file(bytes, kTitleMagic, sections))
        return false;

    const SectionView *header = find_section(sections, 1);
    const SectionView *journal = find_section(sections, 2);
    const SectionView *conf_meta = find_section(sections, 0x100);
    const SectionView *title_ids = find_section(sections, 0x200);
    const SectionView *title_meta = find_section(sections, 0x300);
    const SectionView *progress = find_section(sections, 0x600);
    const SectionView *trophy_meta = find_section(sections, 0x500);
    const SectionView *unlocks = find_section(sections, 0x800);
    if (!header || !journal || !conf_meta || !title_meta || !progress || !trophy_meta || !unlocks
        || header->record_size != sizeof(FileHeaderRecord) || header->record_count != 1
        || journal->record_size != sizeof(JournalRecord) || journal->record_count != 1
        || conf_meta->record_size != sizeof(TitleConfMetaRecord) || conf_meta->record_count != 1
        || title_meta->record_size != sizeof(TitleStaticMetaRecord) || title_meta->record_count != 1
        || progress->record_size < offsetof(TitleProgressRecord, unlocked_mask_packed) + 32 || progress->record_count != 1
        || trophy_meta->record_size < offsetof(TitleTrophyMetaRecord, group_id) + sizeof(uint32_t)
        || unlocks->record_size < offsetof(TitleTrophyUnlockRecord, unlocked_local_tick) + sizeof(uint64_t)) {
        return false;
    }

    const auto header_payload = record_payload(bytes, *header, 0);
    const auto journal_payload = record_payload(bytes, *journal, 0);
    const auto conf_payload = record_payload(bytes, *conf_meta, 0);
    const auto title_payload = record_payload(bytes, *title_meta, 0);
    const auto progress_payload = record_payload(bytes, *progress, 0);
    if (!header_payload || !journal_payload || !conf_payload || !title_payload || !progress_payload
        || read_be32(*header_payload, offsetof(FileHeaderRecord, format_version)) != kTitleFileVersion) {
        return false;
    }
    JournalRecord decoded_journal{};
    if (!decode_journal_record(*journal_payload, decoded_journal) || decoded_journal.state != 0) {
        return false;
    }
    if (out_data)
        out_data->account_id = decoded_journal.account_id;
    TitleProgressRecord decoded_progress{};
    if (!decode_title_progress_record(*progress_payload, decoded_progress))
        return false;

    const size_t comm_id_offset = offsetof(TitleStaticMetaRecord, communication_id);
    const auto comm_begin = title_payload->begin() + comm_id_offset;
    const auto comm_end = std::find(comm_begin, comm_begin + sizeof(TitleStaticMetaRecord::communication_id), 0);
    if (std::string_view(reinterpret_cast<const char *>(title_payload->data() + comm_id_offset),
            static_cast<size_t>(comm_end - comm_begin))
        != expected_comm_id) {
        return false;
    }

    if (!out_data)
        return true;

    if (title_ids) {
        if (title_ids->record_size != sizeof(TitleIdRecord)
            || title_ids->record_count > out_data->title_ids.size()) {
            return false;
        }
        out_data->title_ids = {};
        for (uint32_t i = 0; i < title_ids->record_count; ++i) {
            const auto record = record_payload(bytes, *title_ids, i);
            if (!record)
                return false;
            std::copy_n(record->begin() + offsetof(TitleIdRecord, title_id),
                out_data->title_ids[i].size(), out_data->title_ids[i].begin());
        }
    }

    const uint64_t stored_metadata_revision = read_be64(
        *title_payload, offsetof(TitleStaticMetaRecord, title_metadata_revision));
    const uint32_t stored_count_or_version = read_be32(
        *title_payload, offsetof(TitleStaticMetaRecord, trophy_set_version));
    const bool legacy_hle_layout = stored_count_or_version <= 128
        && (stored_metadata_revision == 0x00010000 || stored_metadata_revision == 0x00010001);
    out_data->title_metadata_revision = legacy_hle_layout ? 0 : stored_metadata_revision;
    out_data->trophy_set_version = legacy_hle_layout
        ? stored_metadata_revision
        : stored_count_or_version;
    out_data->conf_version = read_be32(*title_payload, offsetof(TitleStaticMetaRecord, conf_version));
    out_data->conf_meta_version = read_be32(*conf_payload, offsetof(TitleConfMetaRecord, conf_version));
    out_data->title_flags = read_be32(*title_payload, offsetof(TitleStaticMetaRecord, title_flags));
    out_data->title_journal_sequence = decoded_journal.sequence;
    std::copy_n(conf_payload->begin() + offsetof(TitleConfMetaRecord, archive_sha1),
        out_data->archive_sha1.size(), out_data->archive_sha1.begin());
    const uint32_t declared_trophy_count = legacy_hle_layout ? stored_count_or_version : 0;
    auto trophy_mask = read_bitset(*title_payload, offsetof(TitleStaticMetaRecord, all_mask_packed));
    uint32_t trophy_count = 0;
    for (uint32_t trophy_id = 0; trophy_id < 128; ++trophy_id) {
        if (bit_is_set(trophy_mask, trophy_id))
            trophy_count = trophy_id + 1;
    }
    if (trophy_count == 0) {
        const uint32_t metadata_trophy_count = std::min<uint32_t>(trophy_meta->record_count, 128);
        trophy_count = declared_trophy_count == 0
            ? metadata_trophy_count
            : metadata_trophy_count == 0 ? declared_trophy_count
                                         : std::min(declared_trophy_count, metadata_trophy_count);
        if (trophy_count == 0)
            return false;
        for (uint32_t trophy_id = 0; trophy_id < trophy_count; ++trophy_id)
            trophy_mask[trophy_id >> 5] |= 1u << (trophy_id & 31);
    }
    out_data->trophy_count = trophy_count;
    out_data->progress_revision = decoded_progress.revision != 0
        ? decoded_progress.revision
        : legacy_hle_layout ? 0
                            : stored_metadata_revision;
    out_data->installed_secure_tick = decoded_progress.installed_secure_tick;
    out_data->installed_local_tick = decoded_progress.installed_local_tick;
    out_data->modified_secure_tick = decoded_progress.modified_secure_tick;
    out_data->modified_local_tick = decoded_progress.modified_local_tick;
    out_data->synced_secure_tick = decoded_progress.synced_secure_tick;
    out_data->synced_local_tick = decoded_progress.synced_local_tick;
    out_data->unlocked_mask = read_bitset(
        std::span<const uint8_t>(decoded_progress.unlocked_mask_packed, sizeof(decoded_progress.unlocked_mask_packed)), 0);
    out_data->hidden_mask = read_bitset(*title_payload, offsetof(TitleStaticMetaRecord, hidden_mask_packed));

    constexpr std::array<size_t, 4> grade_offsets{
        offsetof(TitleStaticMetaRecord, platinum_mask_packed),
        offsetof(TitleStaticMetaRecord, gold_mask_packed),
        offsetof(TitleStaticMetaRecord, silver_mask_packed),
        offsetof(TitleStaticMetaRecord, bronze_mask_packed)
    };
    const int32_t grade_values[] = { 1, 2, 3, 4 };
    for (uint32_t i = 0; i < out_data->trophy_count; ++i) {
        out_data->grades[i] = 0;
        out_data->group_ids[i] = -1;
        out_data->platinum_ids[i] = -1;
        out_data->unlocked_local_ticks[i] = 0;
        out_data->unlocked_secure_ticks[i] = 0;
        for (size_t grade = 0; grade < std::size(grade_offsets); ++grade) {
            if ((*title_payload)[grade_offsets[grade] + i / 8] & (1u << (i % 8)))
                out_data->grades[i] = grade_values[grade];
        }
    }

    for (uint32_t i = 0; i < trophy_meta->record_count; ++i) {
        const auto record = record_payload(bytes, *trophy_meta, i);
        if (!record)
            return false;
        const uint32_t trophy_id = read_be32(*record, offsetof(TitleTrophyMetaRecord, trophy_id));
        if (trophy_id >= 128)
            return false;
        if (!bit_is_set(trophy_mask, trophy_id))
            continue;
        out_data->grades[trophy_id] = static_cast<int32_t>(read_be32(*record, offsetof(TitleTrophyMetaRecord, grade)));
        const uint32_t platinum_id = read_be32(*record, offsetof(TitleTrophyMetaRecord, platinum_link_id));
        out_data->platinum_ids[trophy_id] = platinum_id == 0xFFFFFFFFu
            ? -1
            : static_cast<int32_t>(platinum_id);
        const uint32_t group_id = read_be32(*record, offsetof(TitleTrophyMetaRecord, group_id));
        out_data->group_ids[trophy_id] = group_id == 0xFFFFFFFFu
            ? -1
            : static_cast<int32_t>(group_id);
    }

    out_data->group_mask = 0;
    for (size_t group = 0; group < 32; ++group) {
        if ((*title_payload)[offsetof(TitleStaticMetaRecord, group_mask_packed) + group / 8]
            & (1u << (group % 8)))
            out_data->group_mask |= 1u << group;
    }
    out_data->group_count = std::popcount(out_data->group_mask);
    out_data->trophy_count_by_group.fill(0);
    if (out_data->conf_version >= 0x00010001) {
        for (uint32_t i = 0; i < out_data->trophy_count; ++i) {
            const int32_t group_id = out_data->group_ids[i];
            if (group_id >= 0 && group_id < static_cast<int32_t>(out_data->trophy_count_by_group.size()))
                ++out_data->trophy_count_by_group[static_cast<size_t>(group_id)];
        }
        if (out_data->group_count == 0)
            out_data->trophy_count_by_group[0] = out_data->trophy_count;
    } else {
        out_data->trophy_count_by_group[0] = out_data->trophy_count;
    }
    out_data->platinum_trophy_id = -1;
    for (uint32_t i = 0; i < out_data->trophy_count; ++i) {
        if (out_data->grades[i] == 1) {
            out_data->platinum_trophy_id = static_cast<int32_t>(i);
            break;
        }
    }

    out_data->unlocked_flags.fill(0);
    for (uint32_t i = 0; i < unlocks->record_count; ++i) {
        const auto record = record_payload(bytes, *unlocks, i);
        if (!record)
            return false;
        uint32_t trophy_id = 0;
        bool unlocked = false;
        uint32_t flags = 0;
        uint64_t secure_tick = 0;
        uint64_t local_tick = 0;
        if (!decode_title_unlock_record(*record, trophy_id, unlocked, flags, secure_tick, local_tick))
            return false;
        if (trophy_id >= out_data->trophy_count)
            continue;
        if (unlocked) {
            out_data->unlocked_mask[trophy_id >> 5] |= 1u << (trophy_id & 31);
            out_data->unlocked_secure_ticks[trophy_id] = secure_tick;
            out_data->unlocked_local_ticks[trophy_id] = local_tick;
            out_data->unlocked_flags[trophy_id] = flags;
        }
    }

    return true;
}

static std::vector<uint8_t> make_record(uint32_t size) {
    return std::vector<uint8_t>(size, 0);
}

template <typename Record>
static std::vector<uint8_t> make_record() {
    return make_record(static_cast<uint32_t>(sizeof(Record)));
}

static std::vector<uint8_t> encode_user_index_entry_record(const UserIndexEntryRecord &host) {
    auto disk = make_record<UserIndexEntryRecord>();
    std::copy_n(host.communication_id, sizeof(host.communication_id),
        disk.begin() + offsetof(UserIndexEntryRecord, communication_id));
    write_be32(disk, offsetof(UserIndexEntryRecord, active_flag), host.active_flag);
    write_be32(disk, offsetof(UserIndexEntryRecord, conf_source_type), host.conf_source_type);
    std::copy_n(host.conf_sha1, sizeof(host.conf_sha1), disk.begin() + offsetof(UserIndexEntryRecord, conf_sha1));
    write_be32(disk, offsetof(UserIndexEntryRecord, conf_version), host.conf_version);
    write_be32(disk, offsetof(UserIndexEntryRecord, trophy_set_version), host.trophy_set_version);
    write_be32(disk, offsetof(UserIndexEntryRecord, title_flags), host.title_flags);
    write_be64(disk, offsetof(UserIndexEntryRecord, title_metadata_revision), host.title_metadata_revision);
    write_be32(disk, offsetof(UserIndexEntryRecord, title_journal_state), host.title_journal_state);
    write_be32(disk, offsetof(UserIndexEntryRecord, title_journal_flags), host.title_journal_flags);
    write_be64(disk, offsetof(UserIndexEntryRecord, title_journal_sequence), host.title_journal_sequence);
    write_be64(disk, offsetof(UserIndexEntryRecord, progress_revision), host.progress_revision);
    write_be64(disk, offsetof(UserIndexEntryRecord, last_unlocked_secure_tick), host.last_unlocked_secure_tick);
    write_be64(disk, offsetof(UserIndexEntryRecord, last_unlocked_local_tick), host.last_unlocked_local_tick);
    write_be32(disk, offsetof(UserIndexEntryRecord, transaction_journal_state), host.transaction_journal_state);
    write_be32(disk, offsetof(UserIndexEntryRecord, transaction_journal_flags), host.transaction_journal_flags);
    write_be64(disk, offsetof(UserIndexEntryRecord, transaction_journal_sequence), host.transaction_journal_sequence);
    write_be32(disk, offsetof(UserIndexEntryRecord, pending_upload_count), host.pending_upload_count);
    write_be32(disk, offsetof(UserIndexEntryRecord, deferred_upload_count), host.deferred_upload_count);
    return disk;
}

static bool decode_user_index_entry_record(std::span<const uint8_t> disk, UserIndexEntryRecord &host) {
    if (disk.size() != sizeof(UserIndexEntryRecord))
        return false;

    host = {};
    std::copy_n(disk.begin() + offsetof(UserIndexEntryRecord, communication_id),
        sizeof(host.communication_id), host.communication_id);
    host.active_flag = read_be32(disk, offsetof(UserIndexEntryRecord, active_flag));
    host.conf_source_type = read_be32(disk, offsetof(UserIndexEntryRecord, conf_source_type));
    std::copy_n(disk.begin() + offsetof(UserIndexEntryRecord, conf_sha1), sizeof(host.conf_sha1), host.conf_sha1);
    host.conf_version = read_be32(disk, offsetof(UserIndexEntryRecord, conf_version));
    host.trophy_set_version = read_be32(disk, offsetof(UserIndexEntryRecord, trophy_set_version));
    host.title_flags = read_be32(disk, offsetof(UserIndexEntryRecord, title_flags));
    host.title_metadata_revision = read_be64(disk, offsetof(UserIndexEntryRecord, title_metadata_revision));
    host.title_journal_state = read_be32(disk, offsetof(UserIndexEntryRecord, title_journal_state));
    host.title_journal_flags = read_be32(disk, offsetof(UserIndexEntryRecord, title_journal_flags));
    host.title_journal_sequence = read_be64(disk, offsetof(UserIndexEntryRecord, title_journal_sequence));
    host.progress_revision = read_be64(disk, offsetof(UserIndexEntryRecord, progress_revision));
    host.last_unlocked_secure_tick = read_be64(disk, offsetof(UserIndexEntryRecord, last_unlocked_secure_tick));
    host.last_unlocked_local_tick = read_be64(disk, offsetof(UserIndexEntryRecord, last_unlocked_local_tick));
    host.transaction_journal_state = read_be32(disk, offsetof(UserIndexEntryRecord, transaction_journal_state));
    host.transaction_journal_flags = read_be32(disk, offsetof(UserIndexEntryRecord, transaction_journal_flags));
    host.transaction_journal_sequence = read_be64(disk, offsetof(UserIndexEntryRecord, transaction_journal_sequence));
    host.pending_upload_count = read_be32(disk, offsetof(UserIndexEntryRecord, pending_upload_count));
    host.deferred_upload_count = read_be32(disk, offsetof(UserIndexEntryRecord, deferred_upload_count));
    return true;
}

static std::vector<uint8_t> encode_title_progress_record(const TitleProgressRecord &host) {
    auto disk = make_record<TitleProgressRecord>();
    write_be64(disk, offsetof(TitleProgressRecord, revision), host.revision);
    write_be64(disk, offsetof(TitleProgressRecord, installed_secure_tick), host.installed_secure_tick);
    write_be64(disk, offsetof(TitleProgressRecord, installed_local_tick), host.installed_local_tick);
    write_be64(disk, offsetof(TitleProgressRecord, modified_secure_tick), host.modified_secure_tick);
    write_be64(disk, offsetof(TitleProgressRecord, modified_local_tick), host.modified_local_tick);
    write_be64(disk, offsetof(TitleProgressRecord, unlocked_secure_tick), host.unlocked_secure_tick);
    write_be64(disk, offsetof(TitleProgressRecord, unlocked_local_tick), host.unlocked_local_tick);
    write_be64(disk, offsetof(TitleProgressRecord, synced_secure_tick), host.synced_secure_tick);
    write_be64(disk, offsetof(TitleProgressRecord, synced_local_tick), host.synced_local_tick);
    write_be64(disk, offsetof(TitleProgressRecord, server_timestamp), host.server_timestamp);
    write_be32(disk, offsetof(TitleProgressRecord, deferred_count), host.deferred_count);
    std::copy_n(host.unlocked_mask_packed, sizeof(host.unlocked_mask_packed),
        disk.begin() + offsetof(TitleProgressRecord, unlocked_mask_packed));
    return disk;
}

static bool decode_title_progress_record(std::span<const uint8_t> disk, TitleProgressRecord &host) {
    constexpr size_t minimum_size = offsetof(TitleProgressRecord, unlocked_mask_packed)
        + sizeof(TitleProgressRecord::unlocked_mask_packed);
    if (disk.size() < minimum_size)
        return false;

    host = {};
    host.revision = read_be64(disk, offsetof(TitleProgressRecord, revision));
    host.installed_secure_tick = read_be64(disk, offsetof(TitleProgressRecord, installed_secure_tick));
    host.installed_local_tick = read_be64(disk, offsetof(TitleProgressRecord, installed_local_tick));
    host.modified_secure_tick = read_be64(disk, offsetof(TitleProgressRecord, modified_secure_tick));
    host.modified_local_tick = read_be64(disk, offsetof(TitleProgressRecord, modified_local_tick));
    host.unlocked_secure_tick = read_be64(disk, offsetof(TitleProgressRecord, unlocked_secure_tick));
    host.unlocked_local_tick = read_be64(disk, offsetof(TitleProgressRecord, unlocked_local_tick));
    host.synced_secure_tick = read_be64(disk, offsetof(TitleProgressRecord, synced_secure_tick));
    host.synced_local_tick = read_be64(disk, offsetof(TitleProgressRecord, synced_local_tick));
    host.server_timestamp = read_be64(disk, offsetof(TitleProgressRecord, server_timestamp));
    host.deferred_count = read_be32(disk, offsetof(TitleProgressRecord, deferred_count));
    std::copy_n(disk.begin() + offsetof(TitleProgressRecord, unlocked_mask_packed),
        sizeof(host.unlocked_mask_packed), host.unlocked_mask_packed);
    return true;
}

static std::vector<uint8_t> make_header_record(uint32_t format_version) {
    auto record = make_record<FileHeaderRecord>();
    write_be32(record, offsetof(FileHeaderRecord, format_version), format_version);
    write_be32(record, offsetof(FileHeaderRecord, format_flags), kFormatFlagsV1);
    return record;
}

static std::vector<uint8_t> encode_journal_record(const JournalRecord &host) {
    auto disk = make_record<JournalRecord>();
    write_be32(disk, offsetof(JournalRecord, state), host.state);
    write_be32(disk, offsetof(JournalRecord, flags), host.flags);
    write_be64(disk, offsetof(JournalRecord, sequence), host.sequence);
    write_be64(disk, offsetof(JournalRecord, commit_secure_tick), host.commit_secure_tick);
    write_be64(disk, offsetof(JournalRecord, commit_local_tick), host.commit_local_tick);
    write_be64(disk, offsetof(JournalRecord, account_id), host.account_id);
    std::copy_n(host.open_ps_id, sizeof(host.open_ps_id),
        disk.begin() + offsetof(JournalRecord, open_ps_id));
    return disk;
}

static bool decode_journal_record(std::span<const uint8_t> disk, JournalRecord &host) {
    if (disk.size() != sizeof(JournalRecord))
        return false;

    host = {};
    host.state = read_be32(disk, offsetof(JournalRecord, state));
    host.flags = read_be32(disk, offsetof(JournalRecord, flags));
    host.sequence = read_be64(disk, offsetof(JournalRecord, sequence));
    host.commit_secure_tick = read_be64(disk, offsetof(JournalRecord, commit_secure_tick));
    host.commit_local_tick = read_be64(disk, offsetof(JournalRecord, commit_local_tick));
    host.account_id = read_be64(disk, offsetof(JournalRecord, account_id));
    std::copy_n(disk.begin() + offsetof(JournalRecord, open_ps_id),
        sizeof(host.open_ps_id), host.open_ps_id);
    return true;
}

static std::vector<uint8_t> encode_trans_header_record(const TransHeaderRecord &host) {
    auto disk = make_record<TransHeaderRecord>();
    std::copy_n(host.communication_id, sizeof(host.communication_id),
        disk.begin() + offsetof(TransHeaderRecord, communication_id));
    write_be32(disk, offsetof(TransHeaderRecord, slot_capacity), host.slot_capacity);
    write_be32(disk, offsetof(TransHeaderRecord, used_count), host.used_count);
    write_be32(disk, offsetof(TransHeaderRecord, synced_count), host.synced_count);
    write_be32(disk, offsetof(TransHeaderRecord, deferred_count), host.deferred_count);
    std::copy_n(host.server_tag, sizeof(host.server_tag),
        disk.begin() + offsetof(TransHeaderRecord, server_tag));
    return disk;
}

static bool decode_trans_header_record(std::span<const uint8_t> disk, TransHeaderRecord &host) {
    if (disk.size() != sizeof(TransHeaderRecord))
        return false;

    host = {};
    std::copy_n(disk.begin() + offsetof(TransHeaderRecord, communication_id),
        sizeof(host.communication_id), host.communication_id);
    host.slot_capacity = read_be32(disk, offsetof(TransHeaderRecord, slot_capacity));
    host.used_count = read_be32(disk, offsetof(TransHeaderRecord, used_count));
    host.synced_count = read_be32(disk, offsetof(TransHeaderRecord, synced_count));
    host.deferred_count = read_be32(disk, offsetof(TransHeaderRecord, deferred_count));
    std::copy_n(disk.begin() + offsetof(TransHeaderRecord, server_tag),
        sizeof(host.server_tag), host.server_tag);
    return true;
}

static std::vector<uint8_t> encode_trans_slot_record(const TransSlotRecord &host) {
    auto disk = make_record<TransSlotRecord>();
    write_be32(disk, offsetof(TransSlotRecord, slot_index), host.slot_index);
    write_be32(disk, offsetof(TransSlotRecord, transaction_type), host.transaction_type);
    write_be32(disk, offsetof(TransSlotRecord, flags), host.flags);
    const size_t body_offset = offsetof(TransSlotRecord, body);
    if (host.transaction_type == 1) {
        write_be64(disk, body_offset + offsetof(TransRegisterBody, secure_tick),
            host.body.registration.secure_tick);
        write_be64(disk, body_offset + offsetof(TransRegisterBody, local_tick),
            host.body.registration.local_tick);
        write_be32(disk, body_offset + offsetof(TransRegisterBody, register_flags),
            host.body.registration.register_flags);
    } else if (host.transaction_type == 2) {
        write_be32(disk, body_offset + offsetof(TransUnlockBody, trophy_id), host.body.unlock.trophy_id);
        write_be32(disk, body_offset + offsetof(TransUnlockBody, grade), host.body.unlock.grade);
        write_be32(disk, body_offset + offsetof(TransUnlockBody, unlock_flags), host.body.unlock.unlock_flags);
        write_be64(disk, body_offset + offsetof(TransUnlockBody, secure_tick), host.body.unlock.secure_tick);
        write_be64(disk, body_offset + offsetof(TransUnlockBody, local_tick), host.body.unlock.local_tick);
    }
    return disk;
}

static bool decode_trans_slot_record(std::span<const uint8_t> disk, TransSlotRecord &host) {
    if (disk.size() != sizeof(TransSlotRecord))
        return false;

    host = {};
    host.slot_index = read_be32(disk, offsetof(TransSlotRecord, slot_index));
    host.transaction_type = read_be32(disk, offsetof(TransSlotRecord, transaction_type));
    host.flags = read_be32(disk, offsetof(TransSlotRecord, flags));
    const size_t body_offset = offsetof(TransSlotRecord, body);
    if (host.transaction_type == 1) {
        host.body.registration.secure_tick = read_be64(disk,
            body_offset + offsetof(TransRegisterBody, secure_tick));
        host.body.registration.local_tick = read_be64(disk,
            body_offset + offsetof(TransRegisterBody, local_tick));
        host.body.registration.register_flags = read_be32(disk,
            body_offset + offsetof(TransRegisterBody, register_flags));
    } else if (host.transaction_type == 2) {
        host.body.unlock.trophy_id = read_be32(disk, body_offset + offsetof(TransUnlockBody, trophy_id));
        host.body.unlock.grade = read_be32(disk, body_offset + offsetof(TransUnlockBody, grade));
        host.body.unlock.unlock_flags = read_be32(disk, body_offset + offsetof(TransUnlockBody, unlock_flags));
        host.body.unlock.secure_tick = read_be64(disk, body_offset + offsetof(TransUnlockBody, secure_tick));
        host.body.unlock.local_tick = read_be64(disk, body_offset + offsetof(TransUnlockBody, local_tick));
    }
    return true;
}

static std::vector<uint8_t> make_journal_record(uint64_t sequence, uint64_t commit_secure_tick,
    uint64_t commit_local_tick, uint64_t account_id) {
    JournalRecord host{};
    host.sequence = sequence;
    host.commit_secure_tick = commit_secure_tick;
    host.commit_local_tick = commit_local_tick;
    host.account_id = account_id;
    return encode_journal_record(host);
}

static std::vector<uint8_t> encode_title_unlock_record(uint32_t trophy_id, bool unlocked,
    uint32_t flags, uint64_t secure_tick, uint64_t local_tick) {
    auto record = make_record<TitleTrophyUnlockRecord>();
    write_be32(record, offsetof(TitleTrophyUnlockRecord, trophy_id), trophy_id);
    if (unlocked) {
        write_be32(record, offsetof(TitleTrophyUnlockRecord, state), 1);
        write_be32(record, offsetof(TitleTrophyUnlockRecord, flags), flags);
        write_be64(record, offsetof(TitleTrophyUnlockRecord, unlocked_secure_tick), secure_tick);
        write_be64(record, offsetof(TitleTrophyUnlockRecord, unlocked_local_tick), local_tick);
    }
    return record;
}

static std::vector<uint8_t> make_record_file(uint32_t magic, const std::vector<SectionSpec> &sections) {
    if (sections.size() > 32)
        return {};

    const uint64_t data_offset = kFileHeaderSize + sections.size() * kSectionHeaderSize;
    uint64_t next_offset = data_offset;
    for (const auto &section : sections) {
        if (section.record_size == 0)
            return {};
        const uint64_t stride = section.record_size + kRecordHeaderSize + record_padding(section.record_size);
        if (section.records.size() > (std::numeric_limits<uint64_t>::max() - next_offset) / stride)
            return {};
        next_offset += stride * section.records.size();
    }
    if (next_offset > std::numeric_limits<size_t>::max())
        return {};

    std::vector<uint8_t> bytes(static_cast<size_t>(next_offset), 0);
    write_be32(bytes, 0, magic);
    write_be32(bytes, 4, kRecordFileVersion);
    write_be32(bytes, 8, static_cast<uint32_t>(sections.size()));

    next_offset = data_offset;
    for (size_t i = 0; i < sections.size(); ++i) {
        const auto &section = sections[i];
        const size_t descriptor = kFileHeaderSize + i * kSectionHeaderSize;
        write_be32(bytes, descriptor, section.id);
        write_be32(bytes, descriptor + 4, section.record_size);
        write_be32(bytes, descriptor + 8, 1);
        write_be32(bytes, descriptor + 12, static_cast<uint32_t>(section.records.size()));
        write_be64(bytes, descriptor + 16, next_offset);

        const size_t padding = record_padding(section.record_size);
        for (const auto &record : section.records) {
            if (record.size() != section.record_size)
                return {};
            const size_t record_offset = static_cast<size_t>(next_offset);
            write_be32(bytes, record_offset, section.id);
            write_be32(bytes, record_offset + 4, section.record_size);
            std::copy(record.begin(), record.end(), bytes.begin() + record_offset + kRecordHeaderSize);
            next_offset += section.record_size + kRecordHeaderSize + padding;
        }
    }

    return bytes;
}

static void pack_mask(const std::array<uint32_t, 4> &bits, std::vector<uint8_t> &record, size_t offset) {
    write_bitset(record, offset, bits);
}

bool decode_legacy_trophy_progress(std::span<const uint8_t> bytes, ProgressFileData &data) {
    if (bytes.size() != kLegacySize || read_le32(bytes, 0) != 0x12D5819A)
        return false;

    size_t offset = 4;
    for (auto &word : data.unlocked_mask) {
        word = read_le32(bytes, offset);
        offset += 4;
    }
    for (auto &word : data.hidden_mask) {
        word = read_le32(bytes, offset);
        offset += 4;
    }
    data.group_count = read_le32(bytes, offset);
    offset += 4;
    data.trophy_count = read_le32(bytes, offset);
    offset += 4;
    const uint32_t platinum_id = read_le32(bytes, offset);
    data.platinum_trophy_id = platinum_id == 0xFFFFFFFFu
        ? -1
        : static_cast<int32_t>(platinum_id);
    offset += 4;
    if (data.group_count > data.trophy_count_by_group.size() || data.trophy_count > 128
        || data.platinum_trophy_id < -1 || data.platinum_trophy_id >= 128) {
        return false;
    }
    for (size_t i = 0; i < kLegacyGroupCount; ++i) {
        data.trophy_count_by_group[i] = read_le32(bytes, offset);
        offset += 4;
    }
    for (size_t i = 0; i < data.unlocked_local_ticks.size(); ++i) {
        const uint64_t legacy_time = read_le64(bytes, offset);
        offset += 8;
        uint64_t ticks = legacy_time;
        if (legacy_time != 0 && legacy_time < kUnixEpochTicks) {
            if (legacy_time > (std::numeric_limits<uint64_t>::max() - kUnixEpochTicks) / kTicksPerSecond)
                return false;
            ticks = kUnixEpochTicks + legacy_time * kTicksPerSecond;
        }
        data.unlocked_local_ticks[i] = ticks;
        data.unlocked_secure_ticks[i] = ticks;
    }
    for (auto &grade : data.grades) {
        grade = static_cast<int32_t>(read_le32(bytes, offset));
        offset += 4;
        if (grade < 0 || grade > 4)
            return false;
    }
    return offset == bytes.size();
}

bool decode_title_progress_file(std::span<const uint8_t> bytes, ProgressFileData &data) {
    return parse_title_file(bytes, data.communication_id, &data);
}

bool validate_transaction_progress_file(std::span<const uint8_t> bytes, const std::string &communication_id,
    uint64_t *journal_sequence, ProgressFileData *decoded_data) {
    std::vector<SectionView> sections;
    if (!parse_record_file(bytes, kTransactionMagic, sections))
        return false;

    const SectionView *header = find_section(sections, 1);
    const SectionView *journal = find_section(sections, 2);
    const SectionView *trans_header = find_section(sections, 0x100);
    const SectionView *slots = find_section(sections, 0x200);
    if (!header || !journal || !trans_header || !slots
        || header->record_size != sizeof(FileHeaderRecord) || header->record_count != 1
        || journal->record_size != sizeof(JournalRecord) || journal->record_count != 1
        || trans_header->record_size != sizeof(TransHeaderRecord) || trans_header->record_count != 1
        || slots->record_size != sizeof(TransSlotRecord) || slots->record_count != kTransactionCapacity) {
        return false;
    }
    const auto header_payload = record_payload(bytes, *header, 0);
    const auto journal_payload = record_payload(bytes, *journal, 0);
    const auto trans_payload = record_payload(bytes, *trans_header, 0);
    if (!header_payload || !journal_payload || !trans_payload
        || read_be32(*header_payload, offsetof(FileHeaderRecord, format_version)) != kTransactionFileVersion) {
        return false;
    }
    JournalRecord decoded_journal{};
    TransHeaderRecord decoded_trans_header{};
    if (!decode_journal_record(*journal_payload, decoded_journal) || decoded_journal.state != 0
        || !decode_trans_header_record(*trans_payload, decoded_trans_header)) {
        return false;
    }
    const auto comm_end = std::find(decoded_trans_header.communication_id,
        decoded_trans_header.communication_id + sizeof(decoded_trans_header.communication_id), 0);
    const std::string_view stored_comm_id(decoded_trans_header.communication_id,
        static_cast<size_t>(comm_end - decoded_trans_header.communication_id));
    if (stored_comm_id != communication_id)
        return false;

    for (uint32_t index = 0; index < slots->record_count; ++index) {
        const auto slot_payload = record_payload(bytes, *slots, index);
        TransSlotRecord decoded_slot{};
        if (!slot_payload || !decode_trans_slot_record(*slot_payload, decoded_slot))
            return false;
        if (decoded_data && decoded_slot.transaction_type == 1) {
            decoded_data->registration_flags = decoded_slot.body.registration.register_flags;
            decoded_data->registration_slot_flags = decoded_slot.flags;
        } else if (decoded_data && decoded_slot.transaction_type == 2
            && decoded_slot.body.unlock.trophy_id < decoded_data->transaction_slot_flags.size()) {
            const uint32_t trophy_id = decoded_slot.body.unlock.trophy_id;
            decoded_data->transaction_slot_flags[trophy_id] = decoded_slot.flags;
            if (decoded_slot.body.unlock.unlock_flags != 0)
                decoded_data->unlocked_flags[trophy_id] = decoded_slot.body.unlock.unlock_flags;
        }
    }
    if (journal_sequence)
        *journal_sequence = decoded_journal.sequence;
    return true;
}

static bool promote_title_id(std::array<std::array<uint8_t, 16>, 16> &title_ids, std::string_view title_id) {
    if (title_id.empty())
        return true;

    std::array<uint8_t, 16> current_title_id{};
    if (title_id.size() > current_title_id.size())
        return false;
    std::copy(title_id.begin(), title_id.end(), current_title_id.begin());
    const auto existing = std::find(title_ids.begin(), title_ids.end(), current_title_id);
    if (existing != title_ids.end()) {
        std::rotate(title_ids.begin(), existing, std::next(existing));
        return true;
    }

    const auto empty_slot = std::find_if(title_ids.begin(), title_ids.end(), [](const auto &record) {
        return std::all_of(record.begin(), record.end(), [](uint8_t byte) { return byte == 0; });
    });
    const auto write_slot = empty_slot == title_ids.end() ? std::prev(title_ids.end()) : empty_slot;
    *write_slot = current_title_id;
    std::rotate(title_ids.begin(), write_slot, std::next(write_slot));
    return true;
}

struct TransactionCounts {
    uint32_t used = 0;
    uint32_t synced = 0;
    uint32_t deferred = 0;
};

static bool calculate_transaction_counts(const ProgressFileData &data, uint32_t unlocked_count,
    TransactionCounts &counts) {
    counts = {};
    counts.used = unlocked_count + 1;

    const auto count_slot = [&counts](uint32_t flags) {
        if ((flags & 1u) != 0)
            ++counts.synced;
        if ((flags & 2u) != 0)
            ++counts.deferred;
    };
    count_slot(data.registration_slot_flags);

    for (uint32_t trophy = 0; trophy < data.trophy_count; ++trophy) {
        if (!bit_is_set(data.unlocked_mask, trophy))
            continue;

        const uint32_t unlock_flags = data.unlocked_flags[trophy] != 0
            ? data.unlocked_flags[trophy]
            : (data.account_id != 0 ? 0x2000u : 0x1000u) | 0x8000u;
        uint32_t slot_flags = data.transaction_slot_flags[trophy];
        if (slot_flags == 0 && (unlock_flags & 0x8000u) != 0)
            slot_flags = 2u;
        count_slot(slot_flags);
    }

    return counts.used <= kTransactionCapacity
        && counts.synced <= counts.used
        && counts.deferred <= counts.used - counts.synced;
}

bool encode_native_progress_files(const ProgressFileData &data, std::vector<uint8_t> &title_file,
    std::vector<uint8_t> &transaction_file) {
    if (data.communication_id.empty() || data.communication_id.size() > 15
        || data.title_id.size() > 16
        || data.trophy_count > 128 || data.group_count > data.trophy_count_by_group.size()
        || data.trophy_set_version > std::numeric_limits<uint32_t>::max()
        || (data.conf_version != 0x00010000 && data.conf_version != 0x00010001)) {
        return false;
    }

    const uint64_t now = detail::current_trophy_tick();
    const uint64_t title_sequence = data.title_journal_sequence != 0
        ? data.title_journal_sequence
        : std::max<uint64_t>(1, data.progress_revision);
    const uint64_t transaction_sequence = data.transaction_journal_sequence != 0
        ? data.transaction_journal_sequence
        : title_sequence;
    std::array<uint32_t, 4> all_mask{};
    std::array<uint32_t, 4> grade_masks[4]{};
    const TrophyTicks latest_unlocked = latest_unlocked_ticks(data);
    uint32_t unlocked_count = 0;
    uint32_t deferred_unlock_count = 0;
    const uint32_t default_unlock_flags = (data.account_id != 0 ? 0x2000u : 0x1000u) | 0x8000u;
    for (uint32_t i = 0; i < data.trophy_count; ++i) {
        const int32_t grade = data.grades[i];
        if (grade < 1 || grade > 4)
            return false;
        all_mask[i >> 5] |= 1u << (i & 31);
        grade_masks[static_cast<size_t>(grade - 1)][i >> 5] |= 1u << (i & 31);
        if (bit_is_set(data.unlocked_mask, i)) {
            ++unlocked_count;
            const uint32_t flags = data.unlocked_flags[i] != 0 ? data.unlocked_flags[i] : default_unlock_flags;
            if ((flags & 0x8000u) != 0)
                ++deferred_unlock_count;
        }
    }
    if (unlocked_count + 1 > kTransactionCapacity)
        return false;
    TransactionCounts transaction_counts;
    if (!calculate_transaction_counts(data, unlocked_count, transaction_counts))
        return false;
    const uint64_t journal_commit_secure_tick = latest_unlocked.secure != 0
        ? latest_unlocked.secure
        : now;
    const uint64_t journal_commit_local_tick = latest_unlocked.local != 0
        ? latest_unlocked.local
        : now;

    const bool supports_groups = data.conf_version >= 0x00010001;
    const uint32_t group_records = supports_groups
        ? data.group_count + ((data.group_mask & 1u) != 0 ? 1u : 2u)
        : 0u;

    std::vector<SectionSpec> title_sections;
    title_sections.push_back({ 1, static_cast<uint32_t>(sizeof(FileHeaderRecord)), { make_header_record(kTitleFileVersion) } });
    title_sections.push_back({ 2, static_cast<uint32_t>(sizeof(JournalRecord)), { make_journal_record(title_sequence, journal_commit_secure_tick, journal_commit_local_tick, data.account_id) } });

    auto conf_meta = make_record<TitleConfMetaRecord>();
    write_be32(conf_meta, offsetof(TitleConfMetaRecord, source_type), 1);
    write_be32(conf_meta, offsetof(TitleConfMetaRecord, conf_kind), 1);
    std::copy(data.archive_sha1.begin(), data.archive_sha1.end(),
        conf_meta.begin() + offsetof(TitleConfMetaRecord, archive_sha1));
    write_be32(conf_meta, offsetof(TitleConfMetaRecord, conf_version), data.conf_meta_version);
    title_sections.push_back({ 0x100, static_cast<uint32_t>(sizeof(TitleConfMetaRecord)), { std::move(conf_meta) } });

    auto encoded_title_ids = data.title_ids;
    if (!promote_title_id(encoded_title_ids, data.title_id))
        return false;
    std::vector<std::vector<uint8_t>> title_id_records;
    title_id_records.reserve(encoded_title_ids.size());
    for (const auto &title_id : encoded_title_ids) {
        auto record = make_record<TitleIdRecord>();
        std::copy(title_id.begin(), title_id.end(), record.begin() + offsetof(TitleIdRecord, title_id));
        title_id_records.push_back(std::move(record));
    }
    title_sections.push_back({ 0x200, static_cast<uint32_t>(sizeof(TitleIdRecord)), std::move(title_id_records) });

    auto static_meta = make_record<TitleStaticMetaRecord>();
    std::copy(data.communication_id.begin(), data.communication_id.end(),
        static_meta.begin() + offsetof(TitleStaticMetaRecord, communication_id));
    const uint64_t title_metadata_revision = data.title_metadata_revision != 0
        ? data.title_metadata_revision
        : std::max<uint64_t>(1, data.progress_revision);
    write_be64(static_meta, offsetof(TitleStaticMetaRecord, title_metadata_revision), title_metadata_revision);
    write_be32(static_meta, offsetof(TitleStaticMetaRecord, conf_version), data.conf_version);
    write_be32(static_meta, offsetof(TitleStaticMetaRecord, trophy_set_version),
        static_cast<uint32_t>(data.trophy_set_version));
    write_be32(static_meta, offsetof(TitleStaticMetaRecord, title_flags), data.title_flags);
    pack_mask(all_mask, static_meta, offsetof(TitleStaticMetaRecord, all_mask_packed));
    pack_mask(data.hidden_mask, static_meta, offsetof(TitleStaticMetaRecord, hidden_mask_packed));
    constexpr std::array<size_t, 4> grade_mask_offsets{
        offsetof(TitleStaticMetaRecord, platinum_mask_packed),
        offsetof(TitleStaticMetaRecord, gold_mask_packed),
        offsetof(TitleStaticMetaRecord, silver_mask_packed),
        offsetof(TitleStaticMetaRecord, bronze_mask_packed)
    };
    for (size_t i = 0; i < 4; ++i)
        pack_mask(grade_masks[i], static_meta, grade_mask_offsets[i]);
    for (size_t group = 0; group < 32; ++group) {
        if ((data.group_mask & (1u << group)) != 0)
            static_meta[offsetof(TitleStaticMetaRecord, group_mask_packed) + group / 8]
                |= static_cast<uint8_t>(1u << (group % 8));
    }
    title_sections.push_back({ 0x300, static_cast<uint32_t>(sizeof(TitleStaticMetaRecord)), { std::move(static_meta) } });

    std::vector<std::vector<uint8_t>> group_meta;
    std::vector<std::vector<uint8_t>> group_progress;
    group_meta.reserve(group_records);
    group_progress.reserve(group_records);
    for (uint32_t record = 0; record < group_records; ++record) {
        const int32_t group_id = record == 0 ? -1 : static_cast<int32_t>(record - 1);
        std::array<uint32_t, 4> group_mask{};
        uint64_t group_unlocked_secure_tick = 0;
        uint64_t group_unlocked_local_tick = 0;
        for (uint32_t trophy = 0; trophy < data.trophy_count; ++trophy) {
            if (group_id < 0 || data.group_ids[trophy] == group_id) {
                if (bit_is_set(all_mask, trophy))
                    group_mask[trophy >> 5] |= 1u << (trophy & 31);
                if (bit_is_set(data.unlocked_mask, trophy)) {
                    group_unlocked_secure_tick = std::max(group_unlocked_secure_tick, data.unlocked_secure_ticks[trophy]);
                    group_unlocked_local_tick = std::max(group_unlocked_local_tick, data.unlocked_local_ticks[trophy]);
                }
            }
        }

        auto meta = make_record<TitleGroupMetaRecord>();
        write_be32(meta, offsetof(TitleGroupMetaRecord, group_id), encode_group_wire_id(group_id));
        pack_mask(group_mask, meta, offsetof(TitleGroupMetaRecord, trophy_mask_packed));
        group_meta.push_back(std::move(meta));

        auto progress = make_record<TitleGroupProgressRecord>();
        write_be32(progress, offsetof(TitleGroupProgressRecord, group_id), encode_group_wire_id(group_id));
        write_be64(progress, offsetof(TitleGroupProgressRecord, unlocked_secure_tick), group_unlocked_secure_tick);
        write_be64(progress, offsetof(TitleGroupProgressRecord, unlocked_local_tick), group_unlocked_local_tick);
        std::array<uint32_t, 4> unlocked_group{};
        for (uint32_t trophy = 0; trophy < data.trophy_count; ++trophy) {
            if ((group_id < 0 || data.group_ids[trophy] == group_id)
                && bit_is_set(data.unlocked_mask, trophy)) {
                unlocked_group[trophy >> 5] |= 1u << (trophy & 31);
            }
        }
        pack_mask(unlocked_group, progress, offsetof(TitleGroupProgressRecord, unlocked_mask_packed));
        group_progress.push_back(std::move(progress));
    }
    title_sections.push_back({ 0x400, static_cast<uint32_t>(sizeof(TitleGroupMetaRecord)), std::move(group_meta) });

    std::vector<std::vector<uint8_t>> trophy_meta;
    std::vector<std::vector<uint8_t>> trophy_unlocks;
    trophy_meta.reserve(data.trophy_count);
    trophy_unlocks.reserve(data.trophy_count);
    for (uint32_t trophy = 0; trophy < data.trophy_count; ++trophy) {
        auto meta = make_record<TitleTrophyMetaRecord>();
        write_be32(meta, offsetof(TitleTrophyMetaRecord, trophy_id), trophy);
        write_be32(meta, offsetof(TitleTrophyMetaRecord, grade), static_cast<uint32_t>(data.grades[trophy]));
        write_be32(meta, offsetof(TitleTrophyMetaRecord, hidden), bit_is_set(data.hidden_mask, trophy) ? 1u : 0u);
        write_be32(meta, offsetof(TitleTrophyMetaRecord, platinum_link_id),
            data.platinum_ids[trophy] < 0 ? 0xFFFFFFFFu : static_cast<uint32_t>(data.platinum_ids[trophy]));
        write_be32(meta, offsetof(TitleTrophyMetaRecord, group_id), supports_groups ? encode_group_wire_id(data.group_ids[trophy]) : encode_group_wire_id(-1));
        if (data.grades[trophy] == 1) {
            std::array<uint32_t, 4> requirements{};
            for (uint32_t candidate = 0; candidate < data.trophy_count; ++candidate) {
                if (data.platinum_ids[candidate] == static_cast<int32_t>(trophy))
                    requirements[candidate >> 5] |= 1u << (candidate & 31);
            }
            pack_mask(requirements, meta, offsetof(TitleTrophyMetaRecord, platinum_requirements_packed));
        }
        trophy_meta.push_back(std::move(meta));

        const bool unlocked = bit_is_set(data.unlocked_mask, trophy);
        const uint32_t flags = unlocked
            ? (data.unlocked_flags[trophy] != 0 ? data.unlocked_flags[trophy] : default_unlock_flags)
            : 0;
        trophy_unlocks.push_back(encode_title_unlock_record(trophy, unlocked, flags,
            data.unlocked_secure_ticks[trophy], data.unlocked_local_ticks[trophy]));
    }
    title_sections.push_back({ 0x500, static_cast<uint32_t>(sizeof(TitleTrophyMetaRecord)), std::move(trophy_meta) });

    TitleProgressRecord progress_host{};
    progress_host.revision = std::max<uint64_t>(1, data.progress_revision);
    progress_host.installed_secure_tick = data.installed_secure_tick != 0 ? data.installed_secure_tick : now;
    progress_host.installed_local_tick = data.installed_local_tick != 0 ? data.installed_local_tick : now;
    progress_host.modified_secure_tick = data.modified_secure_tick != 0 ? data.modified_secure_tick : now;
    progress_host.modified_local_tick = data.modified_local_tick != 0 ? data.modified_local_tick : now;
    progress_host.unlocked_secure_tick = latest_unlocked.secure;
    progress_host.unlocked_local_tick = latest_unlocked.local;
    progress_host.synced_secure_tick = data.synced_secure_tick;
    progress_host.synced_local_tick = data.synced_local_tick;
    progress_host.deferred_count = deferred_unlock_count;
    std::vector<uint8_t> unlocked_mask_packed(sizeof(progress_host.unlocked_mask_packed), 0);
    write_bitset(unlocked_mask_packed, 0, data.unlocked_mask);
    std::copy(unlocked_mask_packed.begin(), unlocked_mask_packed.end(), progress_host.unlocked_mask_packed);
    auto progress = encode_title_progress_record(progress_host);
    title_sections.push_back({ 0x600, static_cast<uint32_t>(sizeof(TitleProgressRecord)), { std::move(progress) } });
    title_sections.push_back({ 0x700, static_cast<uint32_t>(sizeof(TitleGroupProgressRecord)), std::move(group_progress) });
    title_sections.push_back({ 0x800, static_cast<uint32_t>(sizeof(TitleTrophyUnlockRecord)), std::move(trophy_unlocks) });

    std::vector<uint8_t> title_output = make_record_file(kTitleMagic, title_sections);
    if (title_output.empty())
        return false;

    TransHeaderRecord trans_header_host{};
    std::copy(data.communication_id.begin(), data.communication_id.end(), trans_header_host.communication_id);
    trans_header_host.slot_capacity = kTransactionCapacity;
    trans_header_host.used_count = transaction_counts.used;
    trans_header_host.synced_count = transaction_counts.synced;
    trans_header_host.deferred_count = transaction_counts.deferred;
    std::copy(data.server_tag.begin(), data.server_tag.end(), trans_header_host.server_tag);
    std::vector<std::vector<uint8_t>> slots;
    slots.reserve(kTransactionCapacity);
    uint32_t next_unlock_slot = 1;
    for (uint32_t i = 0; i < kTransactionCapacity; ++i) {
        TransSlotRecord slot_host{};
        slot_host.slot_index = i;
        if (i == 0) {
            slot_host.transaction_type = 1;
            slot_host.flags = data.registration_slot_flags;
            slot_host.body.registration.secure_tick = progress_host.installed_secure_tick;
            slot_host.body.registration.local_tick = progress_host.installed_local_tick;
            slot_host.body.registration.register_flags = data.registration_flags;
        }
        slots.push_back(encode_trans_slot_record(slot_host));
    }
    for (uint32_t id = 0; id < data.trophy_count; ++id) {
        if (!bit_is_set(data.unlocked_mask, id))
            continue;
        if (data.grades[id] < 1 || data.grades[id] > 4)
            return false;
        TransSlotRecord slot_host{};
        slot_host.slot_index = next_unlock_slot;
        slot_host.transaction_type = 2;
        const uint32_t unlock_flags = data.unlocked_flags[id] != 0
            ? data.unlocked_flags[id]
            : default_unlock_flags;
        slot_host.flags = data.transaction_slot_flags[id];
        if (slot_host.flags == 0 && (unlock_flags & 0x8000u) != 0)
            slot_host.flags = 2u;
        slot_host.body.unlock.trophy_id = id;
        slot_host.body.unlock.grade = static_cast<uint32_t>(data.grades[id]);
        slot_host.body.unlock.unlock_flags = unlock_flags;
        slot_host.body.unlock.secure_tick = data.unlocked_secure_ticks[id];
        slot_host.body.unlock.local_tick = data.unlocked_local_ticks[id];
        slots[next_unlock_slot] = encode_trans_slot_record(slot_host);
        ++next_unlock_slot;
    }
    auto trans_header = encode_trans_header_record(trans_header_host);

    const std::vector<SectionSpec> trans_sections{
        { 1, static_cast<uint32_t>(sizeof(FileHeaderRecord)), { make_header_record(kTransactionFileVersion) } },
        { 2, static_cast<uint32_t>(sizeof(JournalRecord)), { make_journal_record(transaction_sequence, journal_commit_secure_tick, journal_commit_local_tick, data.account_id) } },
        { 0x100, static_cast<uint32_t>(sizeof(TransHeaderRecord)), { std::move(trans_header) } },
        { 0x200, static_cast<uint32_t>(sizeof(TransSlotRecord)), std::move(slots) }
    };
    std::vector<uint8_t> trans_output = make_record_file(kTransactionMagic, trans_sections);
    if (trans_output.empty())
        return false;

    title_file = std::move(title_output);
    transaction_file = std::move(trans_output);
    return true;
}

bool encode_user_index_file(std::span<const uint8_t> existing_file, const ProgressFileData &data,
    std::vector<uint8_t> &user_index_file) {
    constexpr uint32_t summary_section_id = 0x200;
    constexpr uint32_t flags_section_id = 0x100;
    constexpr uint32_t entries_section_id = 0x300;
    constexpr uint32_t summary_record_size = kUserIndexSummarySectionSize;
    constexpr uint32_t alternate_summary_record_size = static_cast<uint32_t>(sizeof(UserIndexSummaryRecord));
    constexpr uint32_t flags_record_size = static_cast<uint32_t>(sizeof(UserIndexFlagsRecord));
    constexpr uint32_t format_version = 0x00010000;

    if (data.communication_id.empty() || data.communication_id.size() > 15 || data.trophy_count > 128
        || data.trophy_set_version > std::numeric_limits<uint32_t>::max())
        return false;

    const uint64_t now = detail::current_trophy_tick();
    const uint64_t title_sequence = data.title_journal_sequence != 0
        ? data.title_journal_sequence
        : std::max<uint64_t>(1, data.progress_revision);
    const uint64_t transaction_sequence = data.transaction_journal_sequence != 0
        ? data.transaction_journal_sequence
        : title_sequence;
    std::vector<uint8_t> flags = make_record<UserIndexFlagsRecord>();
    std::vector<uint8_t> summary = make_record(summary_record_size);
    std::vector<uint8_t> journal = make_journal_record(now, now, now, data.account_id);
    std::vector<std::vector<uint8_t>> entries;
    uint32_t summary_size = summary_record_size;
    bool valid_existing = false;

    if (!existing_file.empty()) {
        std::vector<SectionView> sections;
        if (parse_record_file(existing_file, kUserIndexMagic, sections)) {
            const SectionView *header_section = find_section(sections, 1);
            const SectionView *journal_section = find_section(sections, 2);
            const SectionView *flags_section = find_section(sections, flags_section_id);
            const SectionView *summary_section = find_section(sections, summary_section_id);
            const SectionView *entries_section = find_section(sections, entries_section_id);
            if (header_section && journal_section && flags_section && summary_section && entries_section
                && header_section->record_size == sizeof(FileHeaderRecord) && header_section->record_count == 1
                && journal_section->record_size == sizeof(JournalRecord) && journal_section->record_count == 1
                && flags_section->record_size == flags_record_size && flags_section->record_count == 1
                && (summary_section->record_size == summary_record_size
                    || summary_section->record_size == alternate_summary_record_size)
                && summary_section->record_count == 1
                && entries_section->record_size == sizeof(UserIndexEntryRecord)) {
                const auto header_payload = record_payload(existing_file, *header_section, 0);
                const auto journal_payload = record_payload(existing_file, *journal_section, 0);
                const auto flags_payload = record_payload(existing_file, *flags_section, 0);
                const auto summary_payload = record_payload(existing_file, *summary_section, 0);
                if (header_payload && journal_payload && flags_payload && summary_payload
                    && read_be32(*header_payload, offsetof(FileHeaderRecord, format_version)) == format_version
                    && read_be32(*journal_payload, offsetof(JournalRecord, state)) == 0) {
                    flags.assign(flags_payload->begin(), flags_payload->end());
                    summary.assign(summary_payload->begin(), summary_payload->end());
                    summary_size = summary_section->record_size;
                    JournalRecord journal_host{};
                    if (!decode_journal_record(*journal_payload, journal_host))
                        return false;
                    journal_host.sequence += 2;
                    journal_host.commit_secure_tick = now;
                    journal_host.commit_local_tick = now;
                    journal = encode_journal_record(journal_host);
                    valid_existing = true;
                    entries.reserve(entries_section->record_count + 1);
                    for (uint32_t index = 0; index < entries_section->record_count; ++index) {
                        const auto record = record_payload(existing_file, *entries_section, index);
                        if (!record)
                            return false;
                        entries.emplace_back(record->begin(), record->end());
                    }
                }
            }
        }
    }

    if (!valid_existing)
        write_be32(flags, offsetof(UserIndexFlagsRecord, flags), 1);

    const std::string_view current_id(data.communication_id);
    int32_t replace_index = -1;
    int32_t reusable_index = -1;
    for (size_t index = 0; index < entries.size(); ++index) {
        const auto &entry = entries[index];
        UserIndexEntryRecord decoded_entry{};
        if (!decode_user_index_entry_record(entry, decoded_entry))
            return false;
        if (decoded_entry.active_flag == 0 && reusable_index < 0)
            reusable_index = static_cast<int32_t>(index);
        const auto id_end = std::find(decoded_entry.communication_id,
            decoded_entry.communication_id + sizeof(decoded_entry.communication_id), '\0');
        const std::string_view entry_id(decoded_entry.communication_id,
            static_cast<size_t>(id_end - decoded_entry.communication_id));
        if (decoded_entry.active_flag == 1 && entry_id == current_id) {
            replace_index = static_cast<int32_t>(index);
            break;
        }
    }

    uint32_t unlocked_count = 0;
    for (uint32_t trophy = 0; trophy < data.trophy_count; ++trophy) {
        if (bit_is_set(data.unlocked_mask, trophy))
            ++unlocked_count;
    }
    TransactionCounts transaction_counts;
    if (!calculate_transaction_counts(data, unlocked_count, transaction_counts))
        return false;
    const TrophyTicks snapshot_ticks = title_snapshot_ticks(data);

    UserIndexEntryRecord current_entry_record{};
    std::copy(data.communication_id.begin(), data.communication_id.end(), current_entry_record.communication_id);
    current_entry_record.active_flag = 1;
    current_entry_record.conf_source_type = 1;
    std::copy(data.archive_sha1.begin(), data.archive_sha1.end(), current_entry_record.conf_sha1);
    current_entry_record.conf_version = data.conf_meta_version;
    current_entry_record.trophy_set_version = static_cast<uint32_t>(data.trophy_set_version);
    current_entry_record.title_flags = data.title_flags;
    current_entry_record.title_metadata_revision = data.title_metadata_revision != 0
        ? data.title_metadata_revision
        : std::max<uint64_t>(1, data.progress_revision);
    current_entry_record.title_journal_sequence = title_sequence;
    current_entry_record.progress_revision = data.progress_revision;
    current_entry_record.last_unlocked_secure_tick = snapshot_ticks.secure;
    current_entry_record.last_unlocked_local_tick = snapshot_ticks.local;
    current_entry_record.transaction_journal_sequence = transaction_sequence;
    current_entry_record.pending_upload_count = transaction_counts.used
        - transaction_counts.synced - transaction_counts.deferred;
    current_entry_record.deferred_upload_count = transaction_counts.deferred;
    std::vector<uint8_t> current_entry = encode_user_index_entry_record(current_entry_record);

    if (replace_index >= 0) {
        entries[static_cast<size_t>(replace_index)] = std::move(current_entry);
    } else if (reusable_index >= 0) {
        entries[static_cast<size_t>(reusable_index)] = std::move(current_entry);
    } else {
        entries.push_back(std::move(current_entry));
    }

    uint32_t total_titles = 0;
    uint32_t installed_titles = 0;
    uint32_t pending_titles = 0;
    uint32_t deferred_titles = 0;
    for (const auto &entry : entries) {
        UserIndexEntryRecord decoded_entry{};
        if (!decode_user_index_entry_record(entry, decoded_entry))
            return false;
        if (decoded_entry.active_flag != 1)
            continue;
        ++total_titles;
        if ((decoded_entry.title_flags & 0x100u) != 0)
            ++installed_titles;
        if (decoded_entry.pending_upload_count != 0)
            ++pending_titles;
        else if (decoded_entry.deferred_upload_count != 0)
            ++deferred_titles;
    }
    write_be32(summary, offsetof(UserIndexSummaryRecord, total_titles), total_titles);
    write_be32(summary, offsetof(UserIndexSummaryRecord, installed_titles), installed_titles);
    write_be32(summary, offsetof(UserIndexSummaryRecord, pending_upload_titles), pending_titles);
    write_be32(summary, offsetof(UserIndexSummaryRecord, deferred_upload_titles), deferred_titles);

    const std::vector<SectionSpec> sections{
        { 1, static_cast<uint32_t>(sizeof(FileHeaderRecord)), { make_header_record(format_version) } },
        { 2, static_cast<uint32_t>(sizeof(JournalRecord)), { std::move(journal) } },
        { summary_section_id, summary_size, { std::move(summary) } },
        { flags_section_id, flags_record_size, { std::move(flags) } },
        { entries_section_id, static_cast<uint32_t>(sizeof(UserIndexEntryRecord)), std::move(entries) }
    };
    user_index_file = make_record_file(kUserIndexMagic, sections);
    return !user_index_file.empty();
}

bool remove_user_index_file_entries(std::span<const uint8_t> existing_file,
    std::span<const std::string> communication_ids, std::vector<uint8_t> &user_index_file) {
    constexpr uint32_t summary_section_id = 0x200;
    constexpr uint32_t flags_section_id = 0x100;
    constexpr uint32_t entries_section_id = 0x300;
    constexpr uint32_t format_version = 0x00010000;
    constexpr uint32_t alternate_summary_record_size = static_cast<uint32_t>(sizeof(UserIndexSummaryRecord));
    constexpr uint32_t flags_record_size = static_cast<uint32_t>(sizeof(UserIndexFlagsRecord));

    if (communication_ids.empty())
        return false;

    std::unordered_set<std::string_view> communication_id_set;
    communication_id_set.reserve(communication_ids.size());
    for (const auto &communication_id : communication_ids) {
        if (communication_id.empty() || communication_id.size() > 15)
            return false;
        communication_id_set.emplace(communication_id);
    }

    std::vector<SectionView> sections;
    if (!parse_record_file(existing_file, kUserIndexMagic, sections))
        return false;
    const SectionView *header_section = find_section(sections, 1);
    const SectionView *journal_section = find_section(sections, 2);
    const SectionView *summary_section = find_section(sections, summary_section_id);
    const SectionView *flags_section = find_section(sections, flags_section_id);
    const SectionView *entries_section = find_section(sections, entries_section_id);
    if (!header_section || !journal_section || !summary_section || !flags_section || !entries_section
        || header_section->record_size != sizeof(FileHeaderRecord) || header_section->record_count != 1
        || journal_section->record_size != sizeof(JournalRecord) || journal_section->record_count != 1
        || summary_section->record_count != 1
        || (summary_section->record_size != alternate_summary_record_size
            && summary_section->record_size != kUserIndexSummarySectionSize)
        || flags_section->record_size != flags_record_size || flags_section->record_count != 1
        || entries_section->record_size != sizeof(UserIndexEntryRecord)) {
        return false;
    }

    const auto header_payload = record_payload(existing_file, *header_section, 0);
    const auto journal_payload = record_payload(existing_file, *journal_section, 0);
    const auto flags_payload = record_payload(existing_file, *flags_section, 0);
    const auto summary_payload = record_payload(existing_file, *summary_section, 0);
    if (!header_payload || !journal_payload || !flags_payload || !summary_payload
        || read_be32(*header_payload, offsetof(FileHeaderRecord, format_version)) != format_version
        || read_be32(*journal_payload, offsetof(JournalRecord, state)) != 0)
        return false;

    JournalRecord journal_host{};
    if (!decode_journal_record(*journal_payload, journal_host))
        return false;
    journal_host.sequence = journal_host.sequence == std::numeric_limits<uint64_t>::max()
        ? journal_host.sequence
        : journal_host.sequence + 1;
    journal_host.commit_secure_tick = detail::current_trophy_tick();
    journal_host.commit_local_tick = detail::current_trophy_tick();
    std::vector<uint8_t> journal = encode_journal_record(journal_host);
    std::vector<uint8_t> summary(summary_payload->begin(), summary_payload->end());
    std::vector<uint8_t> flags(flags_payload->begin(), flags_payload->end());
    std::vector<std::vector<uint8_t>> entries;
    entries.reserve(entries_section->record_count);
    for (uint32_t index = 0; index < entries_section->record_count; ++index) {
        const auto payload = record_payload(existing_file, *entries_section, index);
        if (!payload)
            return false;
        std::vector<uint8_t> entry(payload->begin(), payload->end());
        UserIndexEntryRecord decoded_entry{};
        if (!decode_user_index_entry_record(entry, decoded_entry))
            return false;
        const auto id_end = std::find(decoded_entry.communication_id,
            decoded_entry.communication_id + sizeof(decoded_entry.communication_id), '\0');
        const std::string_view entry_id(decoded_entry.communication_id,
            static_cast<size_t>(id_end - decoded_entry.communication_id));
        if (decoded_entry.active_flag == 1 && communication_id_set.find(entry_id) != communication_id_set.end()) {
            decoded_entry.active_flag = 0;
            entry = encode_user_index_entry_record(decoded_entry);
        }
        entries.push_back(std::move(entry));
    }

    uint32_t total_titles = 0;
    uint32_t installed_titles = 0;
    uint32_t pending_titles = 0;
    uint32_t deferred_titles = 0;
    for (const auto &entry : entries) {
        UserIndexEntryRecord decoded_entry{};
        if (!decode_user_index_entry_record(entry, decoded_entry))
            return false;
        if (decoded_entry.active_flag != 1)
            continue;
        ++total_titles;
        if ((decoded_entry.title_flags & 0x100u) != 0)
            ++installed_titles;
        if (decoded_entry.pending_upload_count != 0)
            ++pending_titles;
        else if (decoded_entry.deferred_upload_count != 0)
            ++deferred_titles;
    }
    write_be32(summary, offsetof(UserIndexSummaryRecord, total_titles), total_titles);
    write_be32(summary, offsetof(UserIndexSummaryRecord, installed_titles), installed_titles);
    write_be32(summary, offsetof(UserIndexSummaryRecord, pending_upload_titles), pending_titles);
    write_be32(summary, offsetof(UserIndexSummaryRecord, deferred_upload_titles), deferred_titles);

    const std::vector<SectionSpec> output_sections{
        { 1, static_cast<uint32_t>(sizeof(FileHeaderRecord)), { make_header_record(format_version) } },
        { 2, static_cast<uint32_t>(sizeof(JournalRecord)), { std::move(journal) } },
        { summary_section_id, summary_section->record_size, { std::move(summary) } },
        { flags_section_id, flags_record_size, { std::move(flags) } },
        { entries_section_id, static_cast<uint32_t>(sizeof(UserIndexEntryRecord)), std::move(entries) }
    };
    user_index_file = make_record_file(kUserIndexMagic, output_sections);
    return !user_index_file.empty();
}

bool remove_user_index_file_entry(std::span<const uint8_t> existing_file, std::string_view communication_id,
    std::vector<uint8_t> &user_index_file) {
    const std::array<std::string, 1> communication_ids{ std::string(communication_id) };
    return remove_user_index_file_entries(existing_file, communication_ids, user_index_file);
}

} // namespace np::trophy

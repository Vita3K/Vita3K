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

#include <util/archive_utils.h>
#include <util/log.h>

extern "C" {
#include <7z.h>
#include <7zAlloc.h>
#include <7zCrc.h>
}

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

struct MemoryInStream {
    ISeekInStream vt;
    std::span<const uint8_t> data;
    size_t pos;
};

SRes memory_read(ISeekInStreamPtr pp, void *buf, size_t *size) {
    auto *stream = Z7_CONTAINER_FROM_VTBL(pp, MemoryInStream, vt);
    *size = std::min(*size, stream->data.size() - stream->pos);
    std::memcpy(buf, stream->data.data() + stream->pos, *size);
    stream->pos += *size;
    return SZ_OK;
}

SRes memory_seek(ISeekInStreamPtr pp, Int64 *pos, ESzSeek origin) {
    auto *stream = Z7_CONTAINER_FROM_VTBL(pp, MemoryInStream, vt);
    Int64 base = 0;
    switch (origin) {
    case SZ_SEEK_SET: base = 0; break;
    case SZ_SEEK_CUR: base = static_cast<Int64>(stream->pos); break;
    case SZ_SEEK_END: base = static_cast<Int64>(stream->data.size()); break;
    default: return SZ_ERROR_PARAM;
    }
    const Int64 new_pos = base + *pos;
    if (new_pos < 0 || static_cast<uint64_t>(new_pos) > stream->data.size())
        return SZ_ERROR_PARAM;
    stream->pos = static_cast<size_t>(new_pos);
    *pos = new_pos;
    return SZ_OK;
}

struct ArchiveReader {
    ISzAlloc alloc_main{ SzAlloc, SzFree };
    ISzAlloc alloc_temp{ SzAllocTemp, SzFreeTemp };
    CLookToRead2 look_stream{};
    CSzArEx db;
    Byte *out_buffer = nullptr;
    size_t out_buffer_size = 0;

    ArchiveReader() {
        SzArEx_Init(&db);
    }
    ~ArchiveReader() {
        ISzAlloc_Free(&alloc_main, out_buffer);
        SzArEx_Free(&db, &alloc_main);
        ISzAlloc_Free(&alloc_main, look_stream.buf);
    }
    ArchiveReader(const ArchiveReader &) = delete;
    ArchiveReader &operator=(const ArchiveReader &) = delete;
};

} // namespace

namespace archive_utils {

bool for_each_7z_file(std::span<const uint8_t> archive, const std::function<bool(const ArchiveFile &)> &on_file) {
    static std::once_flag crc_table_once;
    std::call_once(crc_table_once, CrcGenerateTable);

    MemoryInStream memory_stream{ { memory_read, memory_seek }, archive, 0 };
    ArchiveReader reader;

    LookToRead2_CreateVTable(&reader.look_stream, False);
    constexpr size_t k_input_buffer_size = 1 << 16;
    reader.look_stream.buf = static_cast<Byte *>(ISzAlloc_Alloc(&reader.alloc_main, k_input_buffer_size));
    if (!reader.look_stream.buf) {
        LOG_ERROR("Failed to allocate the 7z input buffer");
        return false;
    }
    reader.look_stream.bufSize = k_input_buffer_size;
    reader.look_stream.realStream = &memory_stream.vt;
    LookToRead2_INIT(&reader.look_stream);

    CSzArEx &db = reader.db;
    if (SzArEx_Open(&db, &reader.look_stream.vt, &reader.alloc_main, &reader.alloc_temp) != SZ_OK) {
        LOG_ERROR("Failed to open the 7z archive");
        return false;
    }

    UInt32 block_index = UINT32_MAX;
    for (UInt32 i = 0; i < db.NumFiles; ++i) {
        if (SzArEx_IsDir(&db, i))
            continue;

        size_t offset = 0;
        size_t size = 0;
        if (SzArEx_Extract(&db, &reader.look_stream.vt, i, &block_index, &reader.out_buffer, &reader.out_buffer_size, &offset, &size, &reader.alloc_main, &reader.alloc_temp) != SZ_OK) {
            LOG_ERROR("Failed to extract file {} from the 7z archive", i);
            return false;
        }

        // The length includes the terminating null
        std::u16string name(SzArEx_GetFileNameUtf16(&db, i, nullptr), u'\0');
        SzArEx_GetFileNameUtf16(&db, i, reinterpret_cast<UInt16 *>(name.data()));
        if (!name.empty())
            name.pop_back();
        // A backslash would be part of the file name on Unix, and could hide a ".." from the caller there
        std::replace(name.begin(), name.end(), u'\\', u'/');

        ArchiveFile file;
        try {
            file.path = std::filesystem::path(name);
        } catch (const std::exception &e) {
            LOG_ERROR("File {} of the 7z archive has an invalid name: {}", i, e.what());
            return false;
        }
        file.data = std::span<const uint8_t>(reader.out_buffer + offset, size);
        // 0x8000 marks the Unix extension, which keeps st_mode in the upper 16 bits
        if (SzBitWithVals_Check(&db.Attribs, i) && (db.Attribs.Vals[i] & 0x8000))
            file.unix_mode = db.Attribs.Vals[i] >> 16;

        if (!on_file(file))
            return false;
    }

    return true;
}

} // namespace archive_utils

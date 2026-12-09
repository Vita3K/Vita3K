// SPDX-License-Identifier: GPL-2.0-or-later
#include <gui-qt/firmware_startup.h>

#include <QDir>
#include <QFile>
#include <QSet>
#include <QtEndian>

#include <miniz.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace firmware_startup {
namespace {

constexpr quint32 absent = 0xffffffffu;
constexpr quint32 max_resource = 32u * 1024u * 1024u;
constexpr quint32 max_image = 8u * 1024u * 1024u;
constexpr quint32 max_dimension = 4096;
constexpr size_t max_string_length = 1024;
constexpr size_t max_string_scan_bytes = 4 * 1024 * 1024;

struct Bytes {
    const QByteArray &data;

    void require(quint64 offset, quint64 length) const {
        if (offset > quint64(data.size()) || length > quint64(data.size()) - offset)
            throw std::runtime_error("Firmware resource range is out of bounds.");
    }

    quint16 u16(quint64 offset) const {
        require(offset, 2);
        return qFromLittleEndian<quint16>(data.constData() + offset);
    }

    quint32 u32(quint64 offset) const {
        require(offset, 4);
        return qFromLittleEndian<quint32>(data.constData() + offset);
    }

    QByteArray slice(quint64 offset, quint64 length) const {
        require(offset, length);
        return data.mid(qsizetype(offset), qsizetype(length));
    }
};

struct Table {
    quint32 offset;
    quint32 size;
};

Table table(const Bytes &bytes, quint32 position) {
    Table result{ bytes.u32(position), bytes.u32(position + 4) };
    bytes.require(result.offset, result.size);
    if (result.size && result.offset < 0x50)
        throw std::runtime_error("Firmware table overlaps the resource header.");
    return result;
}

QByteArray string_at(const Bytes &bytes, Table strings, quint32 offset, size_t &scan_budget) {
    if (offset >= strings.size)
        throw std::runtime_error("Invalid firmware string reference.");
    if (!scan_budget)
        throw std::runtime_error("Firmware string scan budget exceeded.");
    const size_t scan_size = std::min({ size_t(strings.size - offset), max_string_length + 1, scan_budget });
    const char *start = bytes.data.constData() + strings.offset + offset;
    const auto *end = static_cast<const char *>(std::memchr(start, 0, scan_size));
    if (!end) {
        if (scan_size == scan_budget)
            throw std::runtime_error("Firmware string scan budget exceeded.");
        throw std::runtime_error("Unterminated or oversized firmware resource string.");
    }
    const auto length = static_cast<size_t>(end - start);
    // Charge the entire permitted scan: optimized memchr may inspect a full vector.
    scan_budget -= scan_size;
    return QByteArray(start, qsizetype(length));
}

struct GimBlock {
    quint32 header = 0;
    quint32 end = 0;
};

struct GimBlocks {
    GimBlock image;
    GimBlock palette;
};

void find_gim_blocks(const Bytes &bytes, quint32 start, quint32 end, int depth, GimBlocks &result) {
    if (depth > 8)
        throw std::runtime_error("GIM block nesting is too deep.");
    quint32 blocks = 0;
    for (quint64 position = start; position < end;) {
        if (++blocks > 64 || quint64(end) - position < 16)
            throw std::runtime_error("Invalid GIM block list.");
        const quint16 kind = bytes.u16(position);
        const quint32 size = bytes.u32(position + 4);
        const quint32 data_offset = bytes.u32(position + 12);
        if (size < 16 || size > quint64(end) - position || data_offset < 16 || data_offset > size)
            throw std::runtime_error("Invalid GIM block bounds.");
        const auto block_end = quint32(position + size);
        const auto header = quint32(position + data_offset);
        if (kind == 2 || kind == 3)
            find_gim_blocks(bytes, header, block_end, depth + 1, result);
        else if (kind == 4 || kind == 5) {
            auto &target = kind == 4 ? result.image : result.palette;
            if (target.header)
                throw std::runtime_error("Multiple GIM image planes are unsupported.");
            if (block_end - header < 0x30)
                throw std::runtime_error("Truncated GIM image header.");
            target = { header, block_end };
        }
        position = block_end;
    }
}

QImage decode_gim(const QByteArray &data) {
    Bytes bytes{ data };
    bytes.require(0, 16);
    if (data.left(12) != QByteArray("MIG.00.1PSP\0", 12))
        throw std::runtime_error("Unsupported firmware texture signature.");
    GimBlocks blocks;
    find_gim_blocks(bytes, 16, quint32(data.size()), 0, blocks);
    if (!blocks.image.header || !blocks.palette.header)
        throw std::runtime_error("Firmware texture is missing its image or palette.");
    const quint32 image = blocks.image.header;
    const quint32 palette = blocks.palette.header;
    if (bytes.u16(image + 4) != 5 || bytes.u16(image + 6) != 0 || bytes.u16(image + 12) != 8)
        throw std::runtime_error("Expected a linear indexed-eight-bit firmware texture.");
    if (bytes.u16(palette + 4) != 3 || bytes.u16(palette + 12) != 32)
        throw std::runtime_error("Expected a 32-bit RGBA firmware palette.");
    const quint32 width = bytes.u16(image + 8);
    const quint32 height = bytes.u16(image + 10);
    const quint32 alignment = bytes.u16(image + 14);
    const quint32 colors = bytes.u16(palette + 8);
    if (!width || !height || width > max_dimension || height > max_dimension || !alignment || alignment > 256 || !colors || colors > 256)
        throw std::runtime_error("Invalid firmware texture dimensions.");
    const quint64 stride = (quint64(width) + alignment - 1) / alignment * alignment;
    const quint32 pixels_offset = bytes.u32(image + 28);
    const quint32 palette_offset = bytes.u32(palette + 28);
    if (pixels_offset < 0x30 || palette_offset < 0x30)
        throw std::runtime_error("Firmware pixels overlap their headers.");
    const quint64 pixels = quint64(image) + pixels_offset;
    const quint64 rgba = quint64(palette) + palette_offset;
    if (pixels > blocks.image.end || stride * height > blocks.image.end - pixels || rgba > blocks.palette.end || quint64(colors) * 4 > blocks.palette.end - rgba)
        throw std::runtime_error("Truncated firmware texture pixels.");
    QImage result(int(width), int(height), QImage::Format_RGBA8888);
    if (result.isNull())
        throw std::runtime_error("Could not allocate firmware startup image.");
    for (quint32 y = 0; y < height; ++y) {
        uchar *row = result.scanLine(int(y));
        for (quint32 x = 0; x < width; ++x) {
            const quint32 index = quint8(data[qsizetype(pixels + stride * y + x)]);
            if (index >= colors)
                throw std::runtime_error("Firmware texture palette index is invalid.");
            std::memcpy(row + x * 4, data.constData() + rgba + index * 4, 4);
        }
    }
    return result;
}

class Resource {
public:
    explicit Resource(const QByteArray &data)
        : bytes{ data } {
        if (data.size() < 0x50 || quint64(data.size()) > max_resource || data.left(4) != "RCOF" || bytes.u32(4) != 0x110)
            throw std::runtime_error("Unsupported Vita coldboot resource header.");
        tree = table(bytes, 8);
        strings = table(bytes, 32);
        files = table(bytes, 72);
        if (tree.size < 28 || !strings.size)
            throw std::runtime_error("Missing Vita coldboot resource tables.");
    }

    QVector<QImage> read() {
        walk(0, 0);
        if (images.isEmpty() || images.size() > 8)
            throw std::runtime_error("No usable startup graphics in the firmware resource.");
        return images;
    }

private:
    void walk(quint32 offset, int depth) {
        if (depth > 32)
            throw std::runtime_error("Firmware resource nesting is too deep.");
        while (offset != absent) {
            if (visited.size() >= 4096 || visited.contains(offset))
                throw std::runtime_error("Cyclic or oversized firmware resource tree.");
            visited.insert(offset);
            if (offset > tree.size || tree.size - offset < 28)
                throw std::runtime_error("Invalid firmware resource node.");
            const quint64 node = quint64(tree.offset) + offset;
            const QByteArray name = string_at(bytes, strings, bytes.u32(node), string_scan_budget);
            const quint32 count = bytes.u32(node + 4);
            if (count > 64 || quint64(count) * 16 > tree.size - offset - 28)
                throw std::runtime_error("Invalid firmware resource attributes.");
            bool compressed = false;
            bool has_file = false;
            quint32 original_size = 0, file_offset = 0, file_size = 0;
            for (quint32 i = 0; i < count; ++i) {
                const quint64 attribute = node + 28 + quint64(i) * 16;
                const QByteArray key = string_at(bytes, strings, bytes.u32(attribute), string_scan_budget);
                const quint32 kind = bytes.u32(attribute + 4);
                const quint32 value = bytes.u32(attribute + 8);
                if (key == "src" && kind == 8) {
                    if (has_file)
                        throw std::runtime_error("Duplicate firmware texture data reference.");
                    has_file = true;
                    file_offset = value;
                    file_size = bytes.u32(attribute + 12);
                } else if (key == "origsize" && kind == 1) {
                    original_size = value;
                } else if (key == "compress" && kind == 3) {
                    compressed = string_at(bytes, strings, value, string_scan_budget) == "on";
                }
            }
            if (name == "texture" && has_file) {
                if (!file_size || file_offset > files.size || file_size > files.size - file_offset || file_size > max_image || images.size() >= 8)
                    throw std::runtime_error("Invalid firmware texture data reference.");
                QByteArray data = bytes.slice(quint64(files.offset) + file_offset, file_size);
                if (compressed) {
                    if (!original_size || original_size > max_image)
                        throw std::runtime_error("Invalid firmware texture decompression size.");
                    QByteArray expanded(qsizetype(original_size), Qt::Uninitialized);
                    mz_ulong actual = original_size;
                    if (mz_uncompress(reinterpret_cast<unsigned char *>(expanded.data()), &actual, reinterpret_cast<const unsigned char *>(data.constData()), mz_ulong(data.size())) != MZ_OK || actual != original_size)
                        throw std::runtime_error("Firmware texture decompression failed.");
                    data = std::move(expanded);
                }
                images.push_back(decode_gim(data));
            }
            const quint32 child = bytes.u32(node + 20);
            if (child != absent)
                walk(child, depth + 1);
            offset = bytes.u32(node + 16);
        }
    }

    Bytes bytes;
    Table tree{}, strings{}, files{};
    size_t string_scan_budget = max_string_scan_bytes;
    QSet<quint32> visited;
    QVector<QImage> images;
};

} // namespace

Graphics decode_coldboot_resource(const QByteArray &resource) {
    try {
        return { Resource(resource).read(), {} };
    } catch (const std::exception &error) {
        return { {}, QString::fromUtf8(error.what()) };
    }
}

Graphics load(const QString &firmware_root) {
    QFile file(QDir(firmware_root).filePath("vs0/vsh/shell/coldboot_plugin.rco"));
    if (!file.open(QIODevice::ReadOnly))
        return { {}, QStringLiteral("The installed firmware coldboot resource is missing or unreadable.") };
    if (file.size() > max_resource)
        return { {}, QStringLiteral("The installed firmware coldboot resource is too large.") };
    const QByteArray data = file.read(qint64(max_resource) + 1);
    if (data.size() > max_resource || !file.atEnd())
        return { {}, QStringLiteral("The installed firmware coldboot resource is too large.") };
    return decode_coldboot_resource(data);
}

} // namespace firmware_startup

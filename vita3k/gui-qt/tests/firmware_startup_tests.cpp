// SPDX-License-Identifier: GPL-2.0-or-later
#include <gui-qt/firmware_startup.h>

#include <QtEndian>

#include <cstdio>

namespace {
constexpr quint32 absent = 0xffffffffu;

void put(QByteArray &data, quint32 offset, quint32 value) {
    qToLittleEndian(value, data.data() + offset);
}

QByteArray resource(const QByteArray &strings, quint32 nodes = 1, quint32 attributes = 0, quint32 name_offset = 0) {
    const quint32 node_size = 28 + 16 * attributes;
    const quint32 tree_offset = 0x50;
    const quint32 tree_size = node_size * nodes;
    const quint32 string_offset = tree_offset + tree_size;
    QByteArray data(string_offset + strings.size(), '\0');
    data.replace(qsizetype(0), 4, "RCOF", 4);
    put(data, 4, 0x110);
    put(data, 8, tree_offset);
    put(data, 12, tree_size);
    put(data, 32, string_offset);
    put(data, 36, static_cast<quint32>(strings.size()));
    for (quint32 i = 0; i < nodes; ++i) {
        const quint32 at = tree_offset + i * node_size;
        put(data, at, name_offset);
        put(data, at + 4, attributes);
        put(data, at + 16, i + 1 < nodes ? (i + 1) * node_size : absent);
        put(data, at + 20, absent);
    }
    data.replace(string_offset, strings.size(), strings);
    return data;
}

bool expect_error(const char *test, const QByteArray &data, const char *message) {
    const auto result = firmware_startup::decode_coldboot_resource(data);
    if (!result && result.error.contains(QString::fromUtf8(message))) {
        std::printf("PASS: %s\n", test);
        return true;
    }
    std::fprintf(stderr, "FAIL: %s: %s\n", test, qPrintable(result.error));
    return false;
}
} // namespace

int main() {
    QByteArray limit(1024, 'x');
    limit.append('\0');
    QByteArray oversized(1025, 'x');
    oversized.append('\0');
    bool ok = true;
    ok &= expect_error("maximum length accepted", resource(limit), "No usable startup graphics");
    ok &= expect_error("overlong string rejected", resource(oversized), "oversized");
    ok &= expect_error("unterminated string rejected", resource(QByteArray(40, 'x')), "Unterminated");
    ok &= expect_error("out-of-range reference rejected", resource(limit, 1, 0, 1025), "Invalid firmware string reference");
    ok &= expect_error("repeated references exhaust shared scan budget", resource(limit, 64, 64), "scan budget exceeded");
    return ok ? 0 : 1;
}

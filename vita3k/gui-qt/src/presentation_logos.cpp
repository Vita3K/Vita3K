// SPDX-License-Identifier: GPL-2.0-or-later
#include <QDir>
#include <QFile>
#include <QPainter>
#include <QSvgRenderer>
#include <algorithm>
#include <gui-qt/presentation_logos.h>
#include <utility>

namespace {
QImage read_mark(const QString &path, int width, QString &error) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() <= 0 || file.size() > 128 * 1024) {
        error = QStringLiteral("The supplemental startup logo is missing or unreadable: %1").arg(path);
        return {};
    }
    QSvgRenderer svg(file.readAll());
    if (!svg.isValid() || svg.animated()) {
        error = QStringLiteral("The supplemental startup logo is not a valid static SVG: %1").arg(path);
        return {};
    }
    QImage image(width, width, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    svg.render(&painter, QRectF(0, 0, width, width));
    painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
    painter.fillRect(image.rect(), Qt::white);
    painter.end();
    int left = width, top = width, right = -1, bottom = -1;
    for (int y = 0; y < width; ++y) {
        const auto *pixels = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = 0; x < width; ++x) {
            if (qAlpha(pixels[x])) {
                left = std::min(left, x);
                right = std::max(right, x);
                top = std::min(top, y);
                bottom = std::max(bottom, y);
            }
        }
    }
    if (right < left || bottom < top) {
        error = QStringLiteral("The supplemental startup logo contains no visible artwork: %1").arg(path);
        return {};
    }
    return image.copy(QRect(QPoint(left, top), QPoint(right, bottom)));
}
} // namespace

firmware_startup::Graphics load_presentation(const QString &firmware_root, const QString &logo_directory) {
    auto graphics = firmware_startup::load(firmware_root);
    if (!graphics)
        return graphics;
    const QDir directory(logo_directory);
    QImage ps = read_mark(directory.filePath("playstation.svg"), 240, graphics.error);
    if (ps.isNull())
        return { {}, graphics.error };
    QImage vita = read_mark(directory.filePath("playstationvita.svg"), 600, graphics.error);
    if (vita.isNull())
        return { {}, graphics.error };
    graphics.images.prepend(std::move(ps));
    graphics.images.append(std::move(vita));
    return graphics;
}

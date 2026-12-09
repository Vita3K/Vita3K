// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QByteArray>
#include <QImage>
#include <QString>
#include <QVector>

class QWidget;

namespace firmware_startup {

struct Graphics {
    QVector<QImage> images;
    QString error;
    explicit operator bool() const { return error.isEmpty() && !images.isEmpty(); }
};

enum class Result { Completed,
    Cancelled,
    Unavailable };

// Decodes graphics, never guest executable code. All resources stay in the user's firmware.
Graphics decode_coldboot_resource(const QByteArray &resource);
Graphics load(const QString &firmware_root);
Result show(const QString &firmware_root, QWidget *parent = nullptr);
Result show(const Graphics &graphics, QWidget *parent = nullptr);

} // namespace firmware_startup

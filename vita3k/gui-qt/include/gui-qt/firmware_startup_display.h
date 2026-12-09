// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <QElapsedTimer>
#include <QImage>
#include <QTimer>
#include <QVector>
#include <QWidget>
#include <functional>

namespace firmware_startup {
class Display final : public QWidget {
public:
    explicit Display(QVector<QImage> graphics, QWidget *parent = nullptr);
    std::function<void()> on_finished;
    bool finished() const { return sequence_finished; }

protected:
    void paintEvent(QPaintEvent *) override;

private:
    static constexpr qint64 stage_duration = 1800;
    qsizetype stage = 0;
    bool sequence_finished = false;
    QVector<QImage> images;
    QTimer timer;
    QElapsedTimer clock;
};
} // namespace firmware_startup

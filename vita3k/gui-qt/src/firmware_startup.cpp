// SPDX-License-Identifier: GPL-2.0-or-later
#include <QDialog>
#include <QKeyEvent>
#include <QPainter>
#include <QScreen>
#include <QVBoxLayout>
#include <algorithm>
#include <gui-qt/firmware_startup.h>
#include <gui-qt/firmware_startup_display.h>
#include <utility>

namespace firmware_startup {
Display::Display(QVector<QImage> graphics, QWidget *parent)
    : QWidget(parent)
    , images(std::move(graphics)) {
    setAttribute(Qt::WA_OpaquePaintEvent);
    timer.setInterval(16);
    QObject::connect(&timer, &QTimer::timeout, this, [this] {
        if (clock.isValid() && clock.elapsed() >= stage_duration) {
            if (stage + 1 < images.size()) {
                ++stage;
                clock.invalidate();
            } else {
                sequence_finished = true;
                timer.stop();
                update();
                QTimer::singleShot(0, this, [this] {
                    if (on_finished)
                        on_finished();
                });
                return;
            }
        }
        update();
    });
    timer.start();
}

void Display::paintEvent(QPaintEvent *) {
    QPainter painter(this);
    painter.fillRect(rect(), Qt::black);
    if (sequence_finished || images.isEmpty())
        return;
    if (!clock.isValid())
        clock.start();
    const qint64 local = std::min(clock.elapsed(), stage_duration);
    const qreal opacity = std::clamp(std::min(qreal(local) / 220.0, qreal(stage_duration - local) / 220.0), 0.0, 1.0);
    painter.setOpacity(opacity);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    const QImage &image = images[stage];
    const qreal scale = std::min(width() / 960.0, height() / 544.0);
    const QSizeF size(image.width() * scale, image.height() * scale);
    painter.drawImage(QRectF((width() - size.width()) / 2.0, (height() - size.height()) / 2.0, size.width(), size.height()), image);
}

namespace {
class Startup final : public QDialog {
public:
    Startup(QVector<QImage> graphics, QWidget *parent)
        : QDialog(parent) {
        setWindowTitle(tr("PS Vita firmware startup"));
        setWindowFlags(Qt::Dialog | Qt::CustomizeWindowHint | Qt::WindowTitleHint | Qt::WindowCloseButtonHint);
        setModal(true);
        QSize desired(960, 544);
        if (screen())
            desired.scale(screen()->availableGeometry().size() * 0.85, Qt::KeepAspectRatio);
        resize(desired.boundedTo(QSize(960, 544)));
        if (parent)
            move(parent->frameGeometry().center() - rect().center());
        display = new Display(std::move(graphics), this);
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->addWidget(display);
        display->on_finished = [this] { accept(); };
    }

protected:
    void keyPressEvent(QKeyEvent *event) override {
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter || event->key() == Qt::Key_Space) {
            event->accept();
            return;
        }
        QDialog::keyPressEvent(event);
    }
    void accept() override {
        if (display->finished())
            QDialog::accept();
    }

private:
    Display *display = nullptr;
};
} // namespace

Result show(const QString &firmware_root, QWidget *parent) {
    const Graphics graphics = load(firmware_root);
    return show(graphics, parent);
}

Result show(const Graphics &graphics, QWidget *parent) {
    if (!graphics)
        return Result::Unavailable;
    Startup dialog(graphics.images, parent);
    return dialog.exec() == QDialog::Accepted ? Result::Completed : Result::Cancelled;
}
} // namespace firmware_startup

#include <gui-qt/firmware_startup_native.h>
#ifdef _WIN32
#include <QElapsedTimer>
#include <QPainter>
#include <QThread>
#include <algorithm>
#include <gui-qt/presentation_logos.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace firmware_startup {
namespace {
bool draw(HWND window, const QImage &image, double opacity) {
    RECT bounds{};
    if (!GetClientRect(window, &bounds))
        return false;
    const int width = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
    if (width <= 0 || height <= 0)
        return true;
    QImage frame(width, height, QImage::Format_RGB32);
    if (frame.isNull())
        return false;
    frame.fill(Qt::black);
    if (!image.isNull()) {
        QPainter painter(&frame);
        const double scale = std::min(width / 960.0, height / 544.0);
        const double w = image.width() * scale, h = image.height() * scale;
        painter.setOpacity(opacity);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        painter.drawImage(QRectF((width - w) / 2, (height - h) / 2, w, h), image);
    }
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    HDC dc = GetDC(window);
    if (!dc)
        return false;
    const int rows = StretchDIBits(dc, 0, 0, width, height, 0, 0, width, height,
        frame.constBits(), &info, DIB_RGB_COLORS, SRCCOPY);
    ReleaseDC(window, dc);
    return rows != GDI_ERROR && rows != 0;
}
} // namespace
Result present_native(void *handle, const QString &firmware_root, const QString &logo_directory,
    const std::function<bool()> &pump_events) {
    const HWND window = static_cast<HWND>(handle);
    if (!window || !IsWindow(window))
        return Result::Unavailable;
    const auto graphics = load_presentation(firmware_root, logo_directory);
    if (!graphics)
        return Result::Unavailable;
    constexpr qint64 duration = 1800;
    for (const auto &image : graphics.images) {
        QElapsedTimer timer;
        timer.start();
        do {
            if (!pump_events() || !IsWindow(window))
                return Result::Cancelled;
            const auto t = std::min(timer.elapsed(), duration);
            const double opacity = std::clamp(std::min(t / 220.0, (duration - t) / 220.0), 0.0, 1.0);
            if (!draw(window, image, opacity))
                return Result::Unavailable;
            QThread::msleep(16);
        } while (timer.elapsed() < duration);
    }
    if (!pump_events() || !IsWindow(window))
        return Result::Cancelled;
    return draw(window, QImage{}, 0.0) ? Result::Completed : Result::Unavailable;
}
} // namespace firmware_startup
#endif

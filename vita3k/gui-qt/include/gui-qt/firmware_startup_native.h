#pragma once
#ifdef _WIN32
#include <functional>
#include <gui-qt/firmware_startup.h>
namespace firmware_startup {
Result present_native(void *window, const QString &firmware_root, const QString &logo_directory,
    const std::function<bool()> &pump_events);
}
#endif

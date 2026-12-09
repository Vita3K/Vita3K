#pragma once
namespace config {
// A launch-only override; the saved preference is never changed by the CLI.
bool firmware_startup_enabled(bool saved_preference);
} // namespace config

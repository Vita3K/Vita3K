// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <pfsmgr/modes.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace pfsmgr {

class Layer;
using MountId = uint64_t;
constexpr MountId no_mount = 0;

struct MountedLayers {
    MountId base = no_mount;
    MountId patch = no_mount;
};

class Volumes {
public:
    [[nodiscard]] std::optional<MountedLayers> mount(const std::filesystem::path &base, const std::filesystem::path &patch,
        const std::filesystem::path &license_directory, const std::string &title_id,
        Mode mode, const std::string &content_id = {},
        const std::optional<std::array<uint8_t, 16>> &license_key = std::nullopt);
    [[nodiscard]] std::optional<MountId> mount_savedata_volume(const std::filesystem::path &base,
        const std::optional<std::array<uint8_t, 16>> &key = std::nullopt);
    [[nodiscard]] bool refresh_savedata_volume(MountId id);
    std::shared_ptr<const Layer> get(MountId id) const;
    void unmount(MountedLayers layers);
    size_t size() const;

private:
    mutable std::mutex mutex_;
    MountId next_id_ = 1;
    struct Entry {
        std::shared_ptr<const Layer> layer;
        std::optional<std::array<uint8_t, 16>> savedata_key;
        std::filesystem::path savedata_source;
    };
    std::unordered_map<MountId, Entry> layers_;
};

// Return false on inspection failure; found is valid only on success.
// Inspect the databases without opening or authenticating the layer.
[[nodiscard]] bool has_databases(const std::filesystem::path &root, bool &found);
// Treat even an incomplete sce_pfs directory as protected appmeta.
[[nodiscard]] bool has_appmeta_pfs(const std::filesystem::path &root, bool &found);

} // namespace pfsmgr

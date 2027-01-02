// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <pfsmgr/functions.h>
#include <pfsmgr/mounts.h>
#include <util/fs.h>
#include <util/log.h>

#include <limits>
#include <system_error>

namespace pfsmgr {

bool has_databases(const std::filesystem::path &root, bool &found) {
    found = false;
    for (const auto *name : { "files.db", "unicv.db" }) {
        std::error_code error;
        const bool exists = std::filesystem::exists(root / "sce_pfs" / name, error);
        if (error) {
            LOG_ERROR("Cannot inspect PFS database '{}': {}", root / "sce_pfs" / name, error.message());
            return false;
        }
        found |= exists;
    }
    return true;
}

bool has_appmeta_pfs(const std::filesystem::path &root, bool &found) {
    found = false;
    const auto path = root / "sce_pfs";
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error == std::errc::no_such_file_or_directory || (!error && !std::filesystem::exists(status)))
        return true;
    if (error || !std::filesystem::is_directory(status)) {
        LOG_ERROR("Cannot inspect appmeta PFS '{}': {}", path, error ? error.message() : "not a directory");
        return false;
    }
    found = true;
    return true;
}

std::optional<MountId> Volumes::mount_savedata_volume(const std::filesystem::path &base, const std::optional<AesKey> &key) {
    try {
        std::error_code error;
        const auto source = std::filesystem::absolute(base, error);
        if (error) {
            LOG_ERROR("Cannot resolve savedata path '{}': {}", base, error.message());
            return std::nullopt;
        }
        const auto canonical_source = std::filesystem::canonical(source, error);
        if (error) {
            LOG_ERROR("Cannot canonicalize savedata path '{}': {}", source, error.message());
            return std::nullopt;
        }
        auto layer = key ? std::make_shared<Layer>(canonical_source, *key) : std::make_shared<Layer>(canonical_source);
        std::lock_guard lock(mutex_);
        if (next_id_ == no_mount) {
            LOG_ERROR("PFS: mount identifiers exhausted");
            return std::nullopt;
        }
        const auto id = next_id_++;
        layers_.emplace(id, Entry{ std::move(layer), key, source });
        return id;
    } catch (const std::exception &error) {
        LOG_ERROR("Cannot mount savedata '{}': {}", base, error.what());
        return std::nullopt;
    }
}

bool Volumes::refresh_savedata_volume(MountId id) {
    std::lock_guard lock(mutex_);
    const auto entry = layers_.find(id);
    if (entry == layers_.end()) {
        LOG_ERROR("PFS: missing savedata layer {}", id);
        return false;
    }
    try {
        entry->second.layer = entry->second.savedata_key
            ? std::make_shared<Layer>(entry->second.savedata_source, *entry->second.savedata_key)
            : std::make_shared<Layer>(entry->second.savedata_source);
        return true;
    } catch (const std::exception &error) {
        LOG_ERROR("Cannot refresh savedata layer {}: {}", id, error.what());
        return false;
    }
}

std::optional<MountedLayers> Volumes::mount(const std::filesystem::path &base, const std::filesystem::path &patch,
    const std::filesystem::path &license_directory, const std::string &title_id, Mode mode, const std::string &content_id,
    const std::optional<std::array<uint8_t, 16>> &license_key) {
    if (!validate_read_mode(mode))
        return std::nullopt;
    try {
        auto base_layer = open_layer(base, license_directory, title_id, mode, content_id, license_key);
        auto patch_layer = patch.empty() ? nullptr : open_layer(patch, license_directory, title_id, mode, content_id, license_key);

        std::lock_guard lock(mutex_);
        const auto count = static_cast<MountId>(!!base_layer) + static_cast<MountId>(!!patch_layer);
        if (count && (next_id_ == no_mount || count - 1 > std::numeric_limits<MountId>::max() - next_id_)) {
            LOG_ERROR("PFS: mount identifiers exhausted");
            return std::nullopt;
        }
        MountedLayers result;
        if (base_layer) {
            result.base = next_id_++;
            layers_.emplace(result.base, Entry{ std::move(base_layer), std::nullopt, {} });
        }

        try {
            if (patch_layer) {
                result.patch = next_id_++;
                layers_.emplace(result.patch, Entry{ std::move(patch_layer), std::nullopt, {} });
            }
        } catch (const std::exception &error) {
            layers_.erase(result.base);
            LOG_ERROR("Cannot publish PFS patch layer: {}", error.what());
            return std::nullopt;
        }
        return result;
    } catch (const std::exception &error) {
        LOG_ERROR("Cannot mount PFS layers for '{}': {}", base, error.what());
        return std::nullopt;
    }
}

std::shared_ptr<const Layer> Volumes::get(MountId id) const {
    std::lock_guard lock(mutex_);
    const auto it = layers_.find(id);
    return it == layers_.end() ? nullptr : it->second.layer;
}

void Volumes::unmount(MountedLayers layers) {
    std::lock_guard lock(mutex_);
    layers_.erase(layers.base);
    layers_.erase(layers.patch);
}

size_t Volumes::size() const {
    std::lock_guard lock(mutex_);
    return layers_.size();
}

} // namespace pfsmgr

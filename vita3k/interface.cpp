// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include "interface.h"
#include "archive.h"

#include "module/load_module.h"

#include <app/functions.h>
#include <app/session_controller.h>
#include <cheat/functions.h>
#include <config/state.h>
#include <ctime>
#include <ctrl/state.h>
#include <display/functions.h>
#include <display/state.h>
#include <emuenv/state.h>
#include <gxm/functions.h>
#include <io/device.h>
#include <io/functions.h>
#include <io/vfs.h>
#include <kernel/proc_event_handler.h>
#include <kernel/state.h>
#include <lang/state.h>
#include <packages/authmgr.h>
#include <packages/functions.h>
#include <packages/license.h>
#include <packages/pkg.h>
#include <packages/sce_types.h>
#include <packages/sfo.h>
#include <packages/vci.h>
#include <renderer/state.h>
#include <renderer/texture_cache.h>
#include <vfs/mounts.h>

#include <miniz.h>
#include <pugixml.hpp>

#include <appmgr/functions.h>
#include <kernel/sysmem_state.h>
#include <modules/SceAppMgr/SceAppMgr.h>
#include <modules/module_parent.h>
#include <string>
#include <string_view>
#include <util/bytes.h>
#include <util/log.h>
#include <util/string_utils.h>
#include <util/vector_utils.h>
#include <util/vita_theme_utils.h>

#include <gdbstub/functions.h>
#include <gxm/state.h>
#include <stb_image_write.h>

#if USE_DISCORD
#include <app/discord.h>
#endif

#include "patch/patch.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <regex>
#include <set>

typedef std::shared_ptr<mz_zip_archive> ZipPtr;

inline void delete_zip(mz_zip_archive *zip) {
    mz_zip_reader_end(zip);
    delete zip;
}

static size_t write_to_buffer(void *pOpaque, mz_uint64 file_ofs, const void *pBuf, size_t n) {
    vfs::FileBuffer *const buffer = static_cast<vfs::FileBuffer *>(pOpaque);
    assert(file_ofs == buffer->size());
    const uint8_t *const first = static_cast<const uint8_t *>(pBuf);
    const uint8_t *const last = &first[n];
    buffer->insert(buffer->end(), first, last);

    return n;
}

static const char *miniz_get_error(const ZipPtr &zip) {
    return mz_zip_get_error_string(mz_zip_get_last_error(zip.get()));
}

static std::string fallback_theme_root_name(const std::string &content_path) {
    std::string trimmed = content_path;
    while (!trimmed.empty() && ((trimmed.back() == '/') || (trimmed.back() == '\\')))
        trimmed.pop_back();

    if (trimmed.empty())
        return {};

    const auto separator = trimmed.find_last_of("/\\");
    return (separator == std::string::npos) ? trimmed : trimmed.substr(separator + 1);
}

static bool is_nonpdrm(EmuEnvState &emuenv, sfo::SfoAppInfo &app_info, const fs::path &output_path) {
    auto app_license_path = find_license_for_content_id(
        emuenv.vita_fs_path / "ux0/license/app" / app_info.app_title_id, app_info.app_content_id);
    const auto is_patch_found_app_license = (app_info.app_category == "gp") && app_license_path.has_value();
    if (fs::exists(output_path / "sce_sys/package/work.bin") || is_patch_found_app_license) {
        fs::path licpath = is_patch_found_app_license ? *app_license_path : output_path / "sce_sys/package/work.bin";
        LOG_INFO("Installing license and validating PFS: {}", output_path);
        if (!install_nonpdrm_license(emuenv, licpath, output_path)) {
            LOG_ERROR("NoNpDrm installation failed for '{}'", output_path);
            return false;
        }
        return true;
    }

    return false;
}

static std::string theme_directory_id_from_content_id(const std::string &content_id) {
    if (content_id.size() == 36 && content_id[6] == '-' && content_id[16] == '_' && content_id[19] == '-')
        return content_id.substr(7, 9) + "-" + content_id.substr(20);
    return content_id;
}

static bool set_content_path(EmuEnvState &emuenv, sfo::SfoAppInfo &app_info, const bool is_theme, fs::path &dest_path) {
    const auto valid_title_id = app_info.app_title_id.size() == 9
        && std::all_of(app_info.app_title_id.begin(), app_info.app_title_id.end(), [](unsigned char character) {
               return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z')
                   || (character >= '0' && character <= '9');
           });
    if (!valid_title_id) {
        LOG_ERROR("param.sfo has an invalid title ID, not installing it");
        return false;
    }

    const auto app_path = dest_path / "app" / app_info.app_title_id;

    if (app_info.app_category == "ac") {
        if (is_theme) {
            dest_path /= fs::path("theme") / theme_directory_id_from_content_id(app_info.app_content_id);
            app_info.app_title += " (Theme)";
        } else {
            app_info.app_content_id = app_info.app_content_id.substr(20);
            dest_path /= fs::path("addcont") / app_info.app_title_id / app_info.app_content_id;
            app_info.app_title += " (DLC)";
        }
    } else if (app_info.app_category.contains("gp")) {
        if (!fs::exists(app_path) || fs::is_empty(app_path)) {
            LOG_ERROR("Install app before patch");
            return false;
        }
        dest_path /= fs::path("patch") / app_info.app_title_id;
        app_info.app_title += " (Patch)";
    } else {
        dest_path = app_path;
        app_info.app_title += " (App)";
    }

    return true;
}

static std::string set_theme_name(sfo::SfoAppInfo &app_info, const vfs::FileBuffer &buffer, const std::string &fallback_id_hint = {}) {
    std::string content_id;
    std::string title;

    pugi::xml_document doc;
    if (doc.load_buffer(buffer.data(), buffer.size())) {
        const auto info = doc.child("theme").child("InfomationProperty");
        content_id = info.child("m_contentId").text().as_string();
        title = info.child("m_title").child("m_default").text().as_string();
    } else {
        LOG_WARN("Unable to parse theme.xml metadata during install, falling back to folder/title-derived theme identity");
    }

    const std::string resolved_id = vita_theme_utils::resolve_theme_id(
        content_id,
        fallback_id_hint,
        title,
        buffer.empty() ? nullptr : buffer.data(),
        buffer.size());
    app_info.app_content_id = content_id;
    app_info.app_title_id.clear();
    app_info.app_category = "theme";

    if (!title.empty()) {
        app_info.app_title = title;
    } else if (app_info.app_title.empty()) {
        app_info.app_title = resolved_id;
    }

    const auto theme_id = vita_theme_utils::sanitize_theme_id(resolved_id);
    return theme_id.empty() ? "theme" : theme_id;
}

// Writes the entry through a file opened here: mz_zip_reader_extract_to_file also stamps the entry's time on
// the file, which opens it once more and makes extracting many small files more than twice as slow on Windows
static bool extract_entry_to_file(const ZipPtr &zip, const mz_uint index, const fs::path &path) {
    // Errors are set on the archive as mz_zip_reader_extract_to_file sets them, so the caller logs this failure
    FILE *file = FOPEN(path.c_str(), "wb");
    if (!file) {
        mz_zip_set_last_error(zip.get(), MZ_ZIP_FILE_OPEN_FAILED);
        return false;
    }
    bool extracted = mz_zip_reader_extract_to_cfile(zip.get(), index, file, 0);
    if (fclose(file) != 0 && extracted) {
        mz_zip_set_last_error(zip.get(), MZ_ZIP_FILE_CLOSE_FAILED);
        extracted = false;
    }
    return extracted;
}

static bool install_archive_content(EmuEnvState &emuenv, const ZipPtr &zip, const std::vector<std::string> &entry_names, const std::string &content_path, const std::function<void(ArchiveContents)> &progress_callback, const ReinstallCallback &reinstall_callback) {
    std::string sfo_path = "sce_sys/param.sfo";
    std::string theme_path = "theme.xml";
    vfs::FileBuffer buffer, theme;

    const auto is_theme = mz_zip_reader_extract_file_to_callback(zip.get(), (content_path + theme_path).c_str(), &write_to_buffer, &theme, 0);
    const std::string theme_root_name = fallback_theme_root_name(content_path);

    auto output_path{ emuenv.vita_fs_path / "ux0" };
    if (mz_zip_reader_extract_file_to_callback(zip.get(), (content_path + sfo_path).c_str(), &write_to_buffer, &buffer, 0)) {
        if (!sfo::get_param_info(emuenv.app_info, buffer, emuenv.cfg.sys_lang)) {
            LOG_ERROR("{}{} is not a readable param.sfo, not installing it", content_path, sfo_path);
            return false;
        }
        if (!set_content_path(emuenv, emuenv.app_info, is_theme, output_path))
            return false;
    } else if (is_theme) {
        const auto custom_id = set_theme_name(emuenv.app_info, theme, theme_root_name);
        output_path /= fs::path("customtheme") / fs_utils::utf8_to_path(custom_id);
    } else {
        LOG_CRITICAL("miniz error: {} extracting file: {}", miniz_get_error(zip), sfo_path);
        return false;
    }

    std::error_code error;
    const auto created = fs::create_directories(output_path, error);
    if (error) {
        LOG_ERROR("Failed to create {}: {}", output_path, error.message());
        return false;
    }
    if (!created) {
        if (reinstall_callback) {
            if (!reinstall_callback(emuenv.app_info.app_title, emuenv.app_info.app_title_id)) {
                LOG_INFO("{} already installed, skipping", emuenv.app_info.app_title_id);
                if (progress_callback)
                    progress_callback({ {}, {}, 100.f });
                return true;
            }
        }
        fs_utils::remove_tree(output_path, error);
        if (error) {
            LOG_ERROR("Failed to remove {}: {}", output_path, error.message());
            return false;
        }
    }

    const auto update_progress = [&](float progress) {
        if (progress_callback)
            progress_callback({ {}, {}, progress });
    };

    // Avoid repeated filesystem checks for directories while extracting many small archive entries.
    std::set<fs::path> created_directories;
    const auto create_directory = [&](const fs::path &directory) {
        if (!created_directories.insert(directory).second)
            return true;
        std::error_code error;
        fs::create_directories(directory, error);
        if (error) {
            LOG_ERROR("Failed to create {}: {}", directory, error.message());
            return false;
        }
        return true;
    };
    const auto remove_partial_install = [&]() {
        std::error_code error;
        fs::remove_all(output_path, error);
        if (error)
            LOG_WARN("Failed to remove {}: {}", output_path, error.message());
    };

    const auto content_files = static_cast<size_t>(std::count_if(entry_names.begin(), entry_names.end(), [&](const std::string &name) {
        return name.starts_with(content_path);
    }));
    size_t processed_files = 0;
    update_progress(0.f);
    for (mz_uint i = 0; i < entry_names.size(); i++) {
        const std::string &m_filename = entry_names[i];
        if (m_filename.starts_with(content_path)) {
            std::string replace_filename = m_filename.substr(content_path.size());
            const fs::path file_output = fs_utils::generic_path(output_path / fs_utils::utf8_to_path(replace_filename));

            const fs::path normalized_output_path = output_path.lexically_normal();
            const fs::path normalized_file_output = file_output.lexically_normal();
            const fs::path relative_to_output = normalized_file_output.lexically_relative(normalized_output_path);
            if (relative_to_output.empty() || *relative_to_output.begin() == "..") {
                LOG_ERROR("Rejecting archive entry whose path escapes the install directory: {}", m_filename);
                continue;
            }

            if (mz_zip_reader_is_file_a_directory(zip.get(), i)) {
                if (!create_directory(file_output)) {
                    remove_partial_install();
                    return false;
                }
            } else {
                if (!create_directory(file_output.parent_path())) {
                    remove_partial_install();
                    return false;
                }
                LOG_INFO("Extracting {}", file_output);
                if (!extract_entry_to_file(zip, i, file_output)) {
                    LOG_ERROR("Failed to extract {}: {}", file_output, miniz_get_error(zip));
                    remove_partial_install();
                    return false;
                }
            }
            ++processed_files;
            update_progress(content_files ? static_cast<float>(processed_files) / content_files * 99.f : 0.f);
        }
    }

    if (fs::exists(output_path / "sce_sys/package/") && emuenv.app_info.app_title_id.starts_with("PCS")) {
        if (!is_nonpdrm(emuenv, emuenv.app_info, output_path)) {
            LOG_ERROR("{} [{}] could not be decrypted, not installing it", emuenv.app_info.app_title, emuenv.app_info.app_title_id);
            remove_partial_install();
            return false;
        }
    }

    if (!is_theme) {
        const auto ux0 = emuenv.vita_fs_path / "ux0";
        if (output_path == ux0 / "app" / emuenv.app_info.app_title_id) {
            if (!create_appmeta(emuenv.io, emuenv.vita_fs_path, emuenv.app_info.app_title_id, AppmetaInstallType::Application, AppmetaFormat::Protected))
                return false;
        } else if (output_path == ux0 / "patch" / emuenv.app_info.app_title_id) {
            if (!create_appmeta(emuenv.io, emuenv.vita_fs_path, emuenv.app_info.app_title_id, AppmetaInstallType::Patch, AppmetaFormat::Protected))
                return false;
        }
    }

    update_progress(100.f);
    LOG_INFO("{} [{}] installed successfully!", emuenv.app_info.app_title, emuenv.app_info.app_title_id);

    return true;
}

static std::vector<std::string> get_archive_entry_names(const ZipPtr &zip) {
    const mz_uint num_files = mz_zip_reader_get_num_files(zip.get());
    std::vector<std::string> names(num_files);
    std::vector<char> name;
    for (mz_uint i = 0; i < num_files; i++) {
        const mz_uint size = mz_zip_reader_get_filename(zip.get(), i, nullptr, 0);
        if (size == 0)
            continue;
        name.resize(size);
        mz_zip_reader_get_filename(zip.get(), i, name.data(), size);
        names[i].assign(name.data());
    }
    return names;
}

static std::vector<std::string> get_archive_contents_path(const std::vector<std::string> &entry_names) {
    std::vector<std::string> content_path;
    std::string sfo_path = "sce_sys/param.sfo";
    std::string theme_path = "theme.xml";

    for (std::string m_filename : entry_names) {
        if (m_filename.contains("sce_module/steroid.suprx")) {
            LOG_CRITICAL("A Vitamin dump was detected, aborting installation...");
#ifdef __ANDROID__
            // SDL_ShowAndroidToast("Vitamin dumps are not supported!", 1, -1, 0, 0);
#endif
            content_path.clear();
            break;
        }

        const auto is_content = m_filename.contains(sfo_path) || m_filename.contains(theme_path);
        if (is_content) {
            const auto content_type = m_filename.contains(sfo_path) ? sfo_path : theme_path;
            m_filename.erase(m_filename.find(content_type));
            vector_utils::push_if_not_exists(content_path, m_filename);
        }
    }

    return content_path;
}

std::vector<ContentInfo> install_archive(EmuEnvState &emuenv, const fs::path &archive_path, const std::function<void(ArchiveContents)> &progress_callback, const ReinstallCallback &reinstall_callback) {
    if (string_utils::tolower(archive_path.extension().string()) == ".vci") {
        const auto vci_progress = [&](float pct) {
            if (progress_callback)
                progress_callback({ 1.f, 1.f, pct });
        };
        const bool state = install_vci(archive_path, emuenv, vci_progress);
        std::vector<ContentInfo> content_installed{};
        content_installed.push_back({ emuenv.app_info.app_title, emuenv.app_info.app_title_id, emuenv.app_info.app_category, emuenv.app_info.app_content_id, archive_path.string(), state });
        return content_installed;
    }

    FILE *vpk_fp = FOPEN(archive_path.c_str(), "rb");
    if (!vpk_fp) {
        LOG_CRITICAL("Failed to load archive file in path: {}", fs_utils::path_to_utf8(archive_path));
        return {};
    }

    const ZipPtr zip(new mz_zip_archive, delete_zip);
    std::memset(zip.get(), 0, sizeof(*zip));

    if (!mz_zip_reader_init_cfile(zip.get(), vpk_fp, 0, 0)) {
        LOG_CRITICAL("miniz error reading archive: {}", miniz_get_error(zip));
        fclose(vpk_fp);
        return {};
    }

    // Read once: each content looks through every entry for its own files
    const auto entry_names = get_archive_entry_names(zip);
    const auto content_path = get_archive_contents_path(entry_names);
    if (content_path.empty()) {
        fclose(vpk_fp);
        return {};
    }

    const auto count = static_cast<float>(content_path.size());
    float current = 0.f;
    const auto update_progress = [&]() {
        if (progress_callback)
            progress_callback({ count, current, {} });
    };
    update_progress();

    std::vector<ContentInfo> content_installed{};
    for (auto &path : content_path) {
        current++;
        update_progress();
        bool state = install_archive_content(emuenv, zip, entry_names, path, progress_callback, reinstall_callback);
        // Can't use emplace_back due to Clang 15 for macos
        content_installed.push_back({ emuenv.app_info.app_title, emuenv.app_info.app_title_id, emuenv.app_info.app_category, emuenv.app_info.app_content_id, path, state });
    }

    fclose(vpk_fp);
    return content_installed;
}

static std::vector<fs::path> get_contents_path(const fs::path &path) {
    std::vector<fs::path> contents_path;

    for (const auto &p : fs::recursive_directory_iterator(path)) {
        auto filename = p.path().filename();
        const auto is_content = (filename == "param.sfo") || (filename == "theme.xml");
        if (is_content) {
            auto parent_path = p.path().parent_path();
            const auto content_path = (filename == "param.sfo") ? parent_path.parent_path() : parent_path;
            vector_utils::push_if_not_exists(contents_path, content_path);
        }
    }

    return contents_path;
}

bool install_content(EmuEnvState &emuenv, const fs::path &content_path) {
    return install_content(emuenv, content_path, emuenv.app_info);
}

bool install_content(EmuEnvState &emuenv, const fs::path &content_path, sfo::SfoAppInfo &app_info) {
    const auto sfo_path{ content_path / "sce_sys/param.sfo" };
    const auto theme_path{ content_path / "theme.xml" };
    vfs::FileBuffer buffer;

    const auto is_theme = fs::exists(theme_path);
    auto dst_path{ emuenv.vita_fs_path / "ux0" };
    if (fs_utils::read_data(sfo_path, buffer)) {
        if (!sfo::get_param_info(app_info, buffer, emuenv.cfg.sys_lang)) {
            LOG_ERROR("{} is not a readable param.sfo, not installing it", fs_utils::path_to_utf8(sfo_path));
            return false;
        }
        if (!set_content_path(emuenv, app_info, is_theme, dst_path))
            return false;

        if (exists(dst_path)) {
            std::error_code error;
            fs_utils::remove_tree(dst_path, error);
            if (error) {
                LOG_ERROR("Failed to remove {}: {}", dst_path, error.message());
                return false;
            }
        }

    } else if (fs_utils::read_data(theme_path, buffer)) {
        const auto custom_id = set_theme_name(app_info, buffer, fs_utils::path_to_utf8(content_path.filename()));
        dst_path /= fs::path("customtheme") / fs_utils::utf8_to_path(custom_id);
    } else {
        LOG_ERROR("Param.sfo file is missing in path", sfo_path);
        return false;
    }

    if (exists(dst_path)) {
        std::error_code error;
        fs_utils::remove_tree(dst_path, error);
        if (error) {
            LOG_ERROR("Failed to remove {}: {}", dst_path, error);
            return false;
        }
    }

    if (!fs_utils::copy_directory_contents(content_path, dst_path)) {
        LOG_ERROR("Failed to copy directory to: {}", dst_path);
        return false;
    }

    if ((fs::exists(dst_path / "sce_sys/package/work.bin") || app_info.app_category == "gp")
        && !is_nonpdrm(emuenv, app_info, dst_path))
        return false;

    if (!is_theme) {
        const auto ux0 = emuenv.vita_fs_path / "ux0";
        if (dst_path == ux0 / "app" / app_info.app_title_id) {
            if (!create_appmeta(emuenv.io, emuenv.vita_fs_path, app_info.app_title_id, AppmetaInstallType::Application, AppmetaFormat::Protected))
                return false;
        } else if (dst_path == ux0 / "patch" / app_info.app_title_id) {
            if (!create_appmeta(emuenv.io, emuenv.vita_fs_path, app_info.app_title_id, AppmetaInstallType::Patch, AppmetaFormat::Protected))
                return false;
        }
    }

    LOG_INFO("{} [{}] installed successfully!", app_info.app_title, app_info.app_title_id);

    return true;
}

uint32_t install_contents(EmuEnvState &emuenv, const fs::path &path, const std::function<void(const std::string &, const std::string &)> &installed_callback) {
    const auto src_path = get_contents_path(path);

    LOG_WARN_IF(src_path.empty(), "No found any content compatible on this path: {}", path);

    uint32_t installed = 0;
    for (const auto &src : src_path) {
        if (install_content(emuenv, src)) {
            ++installed;
            if (installed_callback)
                installed_callback(emuenv.app_info.app_title_id, emuenv.app_info.app_category);
        }
    }

    if (installed) {
        LOG_INFO("Successfully installed {} content!", installed);
    }

    return installed;
}

static void do_patches(EmuEnvState &emuenv, const Patches &patches, const SceKernelModuleInfo &sceKernelModuleInfo) {
    for (const auto &patch : patches) {
        if (patch.seg < MODULE_INFO_NUM_SEGMENTS) {
            auto &seg = sceKernelModuleInfo.segments[patch.seg];
            auto seg_ptr = seg.vaddr.cast<uint8_t>();
            if (seg_ptr) {
                LOG_INFO("Patching segment {} at offset 0x{:X} with {} values", patch.seg, patch.offset, patch.values.size());
                if (patch.offset + patch.values.size() <= seg.memsz) {
                    memcpy(seg_ptr.get(emuenv.mem) + patch.offset, patch.values.data(), patch.values.size());
                    emuenv.kernel.invalidate_jit_cache(emuenv.mem, seg.vaddr.address() + patch.offset, patch.values.size());
                } else {
                    LOG_ERROR("Patch out of bounds for segment {} at offset 0x{:X}", patch.seg, patch.offset);
                }
            }
        }
    }
}

// Registers the modules a `$B2` code can pick from along with the cheat file of the title.
static void load_cheats(EmuEnvState &emuenv, const SceKernelModuleInfo &module_info) {
    cheat::unload(emuenv.cheat);

    const cheat::JitInvalidate invalidate_jit = [&emuenv](uint32_t address, size_t size) {
        emuenv.kernel.invalidate_jit_cache(emuenv.mem, address, size);
    };
    cheat::set_enabled(emuenv.cheat, emuenv.cfg.enable_cheats, emuenv.mem, invalidate_jit);

    // A `$B2` code with module index 0 refers to the main executable.
    CheatModule main_module;
    main_module.name = std::string(module_info.module_name, strnlen(module_info.module_name, sizeof(module_info.module_name)));
    static_assert(main_module.segments.size() == MODULE_INFO_NUM_SEGMENTS);
    for (size_t i = 0; i < main_module.segments.size(); i++) {
        main_module.segments[i].address = module_info.segments[i].vaddr.address();
        main_module.segments[i].size = module_info.segments[i].memsz;
    }
    cheat::add_module(emuenv.cheat, main_module);

    if (cheat::load(emuenv.cheat, emuenv.cheat_path, emuenv.io.title_id)) {
        LOG_INFO("{} cheats are turned on for {}", cheat::enabled_cheat_count(emuenv.cheat), emuenv.io.title_id);
    }
}

static ExitCode load_app_impl(SceUID &main_module_id, EmuEnvState &emuenv, const AppLaunchRequest &launch_request) {
    const std::string self_path = !launch_request.self_path.empty()
        ? launch_request.self_path
        : !emuenv.cfg.self_path.empty() ? emuenv.cfg.self_path
                                        : EBOOT_PATH;
    emuenv.self_path = self_path;
    emuenv.self_name = fs_utils::path_to_utf8(fs::path(emuenv.self_path).filename());
    authmgr::ApplicationLicenseInfo application_license;
    if (authmgr::resolve_application_license(emuenv.vita_fs_path, emuenv.io.title_id, emuenv.io.content_id, application_license)
        == authmgr::ApplicationLicenseStatus::Invalid)
        return ModuleLoadFailed;
    const auto &application_license_file = application_license.file;
    const auto &self_license_key = application_license.key;
    const auto call_import = [&emuenv](CPUState &cpu, uint32_t nid, SceUID thread_id) {
        return ::call_import(emuenv, cpu, nid, thread_id);
    };
    emuenv.mem.trace_silent_hill = emuenv.io.title_id == "PCSB00115";
    emuenv.mem.trace_trophy_unlocks = true;
    emuenv.mem.trace_np_activity_post_status = true;
    const char *scheduler_test = std::getenv("VITA3K_SH_TEST_SCHEDULER");
    const char *late_wait_test = std::getenv("VITA3K_SH_TEST_LATE_WAIT");
    emuenv.mem.silent_hill_late_wait_experiment = emuenv.mem.trace_silent_hill && late_wait_test && std::strcmp(late_wait_test, "1") == 0;
    emuenv.mem.silent_hill_scheduler_experiment = emuenv.mem.silent_hill_late_wait_experiment
        || (emuenv.mem.trace_silent_hill && scheduler_test && std::strcmp(scheduler_test, "1") == 0);
    const bool thread_scheduler = emuenv.cfg.current_config.thread_scheduler || emuenv.mem.silent_hill_scheduler_experiment;
    emuenv.kernel.process_exit_callback = [&emuenv](int res, std::optional<AppLaunchRequest> relaunch) {
        emuenv.post_app_launch_request(relaunch.value_or(AppLaunchRequest{ .reason = AppLaunchReason::ProcessExit, .exit_code = res }));
    };
    if (!emuenv.kernel.init(emuenv.mem, call_import, emuenv.cfg.current_config.cpu_opt,
            emuenv.cfg.current_config.cpu_fastmem, thread_scheduler)) {
        LOG_WARN("Failed to init kernel!");
        return KernelInitFailed;
    }
    ProcessBudgetType budget_type = ProcessBudgetType::game;
    SceUID budget_id = 0;
    if (launch_request.budget_type) {
        switch (*launch_request.budget_type) {
        case AppLaunchBudgetType::mini:
            budget_type = ProcessBudgetType::mini;
            break;
        case AppLaunchBudgetType::game:
            budget_type = ProcessBudgetType::game;
            budget_id = SCE_KERNEL_GAME_BUDGET_ALIAS;
            break;
        case AppLaunchBudgetType::system:
            budget_type = ProcessBudgetType::system;
            budget_id = SCE_KERNEL_SHELL_BUDGET_ALIAS;
            break;
        }
    }
    if (!emuenv.kernel.register_process_identity(emuenv.mem, {
                                                                 .app_path = emuenv.io.app_path,
                                                                 .self_name = emuenv.self_name,
                                                                 .budget_type = budget_type,
                                                                 .budget_id = budget_id,
                                                                 .budget_type_explicit = launch_request.budget_type.has_value(),
                                                                 .self_license_key = self_license_key,
                                                             }))
        return KernelInitFailed;
    if (emuenv.cfg.archive_log) {
        const fs::path log_directory{ emuenv.log_path / "logs" };
        fs::create_directory(log_directory);
        const auto log_path{ log_directory / fs_utils::utf8_to_path(emuenv.io.title_id + " - [" + string_utils::remove_special_chars(emuenv.current_app_title) + "].log") };
        if (logging::add_sink(log_path) != Success)
            return InitConfigFailed;
        logging::set_level(static_cast<spdlog::level::level_enum>(emuenv.cfg.log_level));
    }

    LOG_INFO("CPU Optimisation state: {}", emuenv.cfg.current_config.cpu_opt);
    LOG_INFO("ngs state: {}", emuenv.cfg.current_config.ngs_enable);
    LOG_INFO("Resolution multiplier: {}", emuenv.cfg.resolution_multiplier);

    if (emuenv.ctrl.controllers_num) {
        LOG_INFO("{} Controllers Connected", emuenv.ctrl.controllers_num);
        for (auto controller_it = emuenv.ctrl.controllers.begin(); controller_it != emuenv.ctrl.controllers.end(); ++controller_it) {
            LOG_INFO("Controller {}: {}", controller_it->second.port, controller_it->second.name);
        }
        if (emuenv.ctrl.has_motion_support)
            LOG_INFO("Controller has motion support");
    }
    constexpr std::array modules_mode_names{ "Automatic", "Auto & Manual", "Manual" };
    LOG_INFO("modules mode: {}", modules_mode_names.at(emuenv.cfg.current_config.modules_mode));
    if ((emuenv.cfg.current_config.modules_mode != ModulesMode::AUTOMATIC) && !emuenv.cfg.current_config.lle_modules.empty()) {
        std::string modules;
        for (const auto &mod : emuenv.cfg.current_config.lle_modules) {
            modules += mod + ",";
        }
        modules.pop_back();
        LOG_INFO("lle-modules: {}", modules);
    }

    LOG_INFO("Title: {}", emuenv.current_app_title);
    LOG_INFO("Serial: {}", emuenv.io.title_id);
    LOG_INFO("Version: {}", emuenv.app_info.app_version);
    LOG_INFO("Category: {}", emuenv.app_info.app_category);

    init_device_paths(emuenv.io, emuenv.vita_fs_path);
    if (!vfs::mount_application_game_data(emuenv.io,
            expand_path(emuenv.io, emuenv.io.app_path.c_str(), emuenv.vita_fs_path),
            application_license_file, emuenv.io.content_id, self_license_key))
        return ModuleLoadFailed;
    try {
        app::recover_savedata_open_psid(emuenv.vita_fs_path);
    } catch (const std::runtime_error &error) {
        LOG_ERROR("Cannot recover savedata identity: {}", error.what());
        return ModuleLoadFailed;
    }
    if (emuenv.io.app_path != "vs0:vsh/shell"
        && !init_savedata_app_path(emuenv.io, emuenv.vita_fs_path, [&emuenv] { return app::get_savedata_identity(emuenv.vita_fs_path, emuenv.regmgr); }))
        return ModuleLoadFailed;

    // Load param.sfo
    emuenv.sfo_handle = {};
    vfs::FileBuffer param_sfo;
    const bool has_application_game_data = emuenv.io.virtual_pfs_mounts.contains(vfs::application_game_data_base_key);
    const bool read_param = !has_application_game_data
        ? fs_utils::read_data(expand_path(emuenv.io, "app0:sce_sys/param.sfo", emuenv.vita_fs_path), param_sfo)
        : read_file_to_buffer(emuenv.io, "app0:sce_sys/param.sfo", emuenv.vita_fs_path, param_sfo, "load_app");
    if (!read_param && has_application_game_data) {
        LOG_ERROR("Cannot read mounted application param.sfo for '{}'", emuenv.io.title_id);
        return ModuleLoadFailed;
    }
    if (read_param)
        sfo::load(emuenv.sfo_handle, param_sfo);
    emuenv.io.safe_memory_size = sfo::safe_memory_size(emuenv.sfo_handle);

    if (!init_exported_vars(emuenv, emuenv.mem))
        return KernelInitFailed;
    init_app_memory(emuenv);

    // Load main executable
    if (!launch_request.self_path.empty()) {
        emuenv.self_path = launch_request.self_path;
    } else {
        emuenv.self_path = !emuenv.cfg.self_path.empty() ? emuenv.cfg.self_path : EBOOT_PATH;
    }

    emuenv.kernel.no_code_extras = emuenv.io.title_id == "PCSG00307";
    main_module_id = load_module(emuenv, "app0:" + emuenv.self_path, SCE_KERNEL_MODULE_FLAG_MAIN);
    Patches shell_patches;

    if (main_module_id >= 0) {
        const auto module = emuenv.kernel.loaded_modules[main_module_id];
        LOG_INFO("Main executable {} ({}) loaded", module->info.module_name, emuenv.self_path);
        emuenv.kernel.auth_id = module->auth_id;
        configure_process_io_access(emuenv.io, emuenv.kernel, emuenv.mem, module->auth_id);
        // The main module runs from the main thread, its start only links it
        if (const ModuleStatus status = start_module(emuenv, *module); !status) {
            LOG_ERROR("Failed to link main executable {}: {}", module->info.module_name, log_hex(status.error()));
            return ModuleLoadFailed;
        }
        const uint32_t module_nid = module->module_nid;
        LOG_INFO("Main executable NID: {} (for the NID attribute of a patch)", fmt::format("0x{:08X}", module_nid));

        const std::string bin = "app0:" + emuenv.self_path;
        Patches patches = get_patches(emuenv.patch_path, emuenv.io.title_id, bin);
        const Patches xml_patches = get_xml_patches(emuenv.patch_path, emuenv.io.title_id, bin, emuenv.app_info.app_version, module_nid);
        patches.insert(patches.end(), xml_patches.begin(), xml_patches.end());
        if (emuenv.io.title_id == "NPXS19999")
            shell_patches = std::move(patches);
        else if (!patches.empty())
            do_patches(emuenv, patches, module->info);
        load_cheats(emuenv, module->info);
    } else
        return FileNotFound;
    // Set self name from self path, can contain folder, get file name only
    emuenv.self_name = fs_utils::path_to_utf8(fs::path(emuenv.self_path).filename());
    if (!preload_process_modules(emuenv, emuenv.mem, emuenv.io))
        LOG_ERROR("Failed to preload one or more process modules; continuing normal boot");

    if (emuenv.io.title_id == "NPXS19999" && !shell_patches.empty()) {
        const auto module = emuenv.kernel.loaded_modules[main_module_id];
        do_patches(emuenv, shell_patches, module->info);
    }

    // Load taiHEN plugins configured for this title
    load_taihen_plugins_for_title(emuenv, emuenv.io.title_id);

    return Success;
}

void toggle_texture_replacement(EmuEnvState &emuenv) {
    emuenv.cfg.current_config.import_textures = !emuenv.cfg.current_config.import_textures;
    emuenv.renderer->get_texture_cache()->set_replacement_state(emuenv.cfg.current_config.import_textures, emuenv.cfg.current_config.export_textures, emuenv.cfg.current_config.export_as_png);
}

bool is_secondary_app_active(EmuEnvState &emuenv) {
    const auto active_app = find_active_secondary_app(emuenv);
    return active_app && active_app->status.process_run_requested;
}

std::vector<uint32_t> get_current_app_frame(EmuEnvState &emuenv, uint32_t &width, uint32_t &height, bool include_background) {
    // Dump the current frame from the emulator display
    std::vector<uint32_t> frame = emuenv.renderer->dump_frame(emuenv.display, width, height, include_background);
    if (frame.empty() || (frame.size() != (width * height))) {
        return {};
    }

    // Force alpha channel to 255 (fully opaque) for every pixel
    for (uint32_t &pixel : frame) {
        pixel |= 0xFF000000;
    }

    return frame;
}

void request_screenshot(EmuEnvState &emuenv) {
    if (emuenv.cfg.screenshot_format == None)
        return;
    if (!emuenv.renderer || !emuenv.renderer->app_session_controller
        || !emuenv.renderer->app_session_controller->get().is_running()) {
        LOG_ERROR("Trying to take a screenshot while not ingame");
        return;
    }
    if (!emuenv.renderer->screenshot_callback) {
        LOG_ERROR("Cannot take a screenshot: the renderer is not ready.");
        return;
    }
    if (emuenv.renderer->screenshot_requested.exchange(true))
        LOG_WARN("A screenshot request is already pending.");
}

void take_screenshot(EmuEnvState &emuenv) {
    if (emuenv.cfg.screenshot_format == None)
        return;

    if (emuenv.io.title_id.empty()) {
        LOG_ERROR("Trying to take a screenshot while not ingame");
        return;
    }

    uint32_t width, height;
    auto frame = get_current_app_frame(emuenv, width, height);
    if (frame.empty()) {
        LOG_ERROR("Failed to take screenshot");
        return;
    }

    const fs::path save_folder = emuenv.shared_path / "screenshots" / fmt::format("{}", string_utils::remove_special_chars(emuenv.current_app_title));
    std::error_code error;
    fs::create_directories(save_folder, error);
    if (error) {
        LOG_ERROR("Failed to create screenshot directory {}: {}", save_folder, error.message());
        return;
    }

    auto t = std::time(nullptr);
    struct tm localtime;
#ifdef _WIN32
    localtime_s(&localtime, &t);
#else
    localtime_r(&t, &localtime);
#endif

    const auto img_format = emuenv.cfg.screenshot_format == JPEG ? ".jpg" : ".png";
    const fs::path save_file = save_folder / fmt::format("{}_{:%Y-%m-%d-%H%M%OS}{}", string_utils::remove_special_chars(emuenv.current_app_title), localtime, img_format);
    constexpr int quality = 85; // google recommended value
    if (emuenv.cfg.screenshot_format == JPEG) {
        if (stbi_write_jpg(fs_utils::path_to_utf8(save_file).c_str(), width, height, 4, frame.data(), quality) == 1)
            LOG_INFO("Successfully saved screenshot to {}", save_file);
        else
            LOG_ERROR("Failed to save screenshot to {}", save_file);
    } else {
        if (stbi_write_png(fs_utils::path_to_utf8(save_file).c_str(), width, height, 4, frame.data(), width * 4) == 1)
            LOG_INFO("Successfully saved screenshot to {}", save_file);
        else
            LOG_ERROR("Failed to save screenshot to {}", save_file);
    }
}

ExitCode load_app(int32_t &main_module_id, EmuEnvState &emuenv) {
    return load_app(main_module_id, emuenv, AppLaunchRequest{
                                                .app_path = emuenv.io.app_path,
                                            });
}

ExitCode load_app(int32_t &main_module_id, EmuEnvState &emuenv, const AppLaunchRequest &launch_request) {
    if (load_app_impl(main_module_id, emuenv, launch_request) != Success) {
        const auto executable_path = vfs::resolve_app_path(emuenv.vita_fs_path, emuenv.io.app_path, emuenv.self_path, emuenv.io.title_id);
        std::string message = fmt::format(fmt::runtime(lang::get(lang::str::load_app_failed_msg)), executable_path);
        LOG_ERROR(message);
        return ModuleLoadFailed;
    }

    if (emuenv.cfg.gdbstub) {
        // The threads wait for the debugger's first continue
        emuenv.kernel.set_threads_suspended(true);
        server_open(emuenv);
    }

#if USE_DISCORD
    if (emuenv.cfg.discord_rich_presence)
        discordrpc::update_presence(emuenv.io.title_id, emuenv.current_app_title);
#endif

    return Success;
}

static std::vector<std::string> split(const std::string &input, const std::string &regex) {
    std::regex re(regex);
    std::sregex_token_iterator
        first{ input.begin(), input.end(), re, -1 },
        last;
    return { first, last };
}

ExitCode run_app(EmuEnvState &emuenv, int32_t main_module_id) {
    return run_app(emuenv, main_module_id, AppLaunchRequest{
                                               .app_path = emuenv.io.app_path,
                                           });
}

ExitCode run_app(EmuEnvState &emuenv, int32_t main_module_id, const AppLaunchRequest &launch_request) {
    std::vector<std::string> cfg_args;
    const auto *args = &launch_request.argv;
    if (args->empty() && !emuenv.cfg.app_args.empty()) {
        cfg_args = split(emuenv.cfg.app_args, ",\\s+");
        args = &cfg_args;
    }
    const auto result = emuenv.kernel.start_process(emuenv.mem, emuenv.io.title_id.c_str(), main_module_id, *args, [&](const ThreadStatePtr &main_thread) {
        emuenv.main_thread_id = main_thread->id;
        emuenv.io.stdio_fds = {
            open_file(emuenv.io, "tty0:", SCE_O_RDONLY, 0, emuenv.vita_fs_path, "run_app"),
            open_file(emuenv.io, "tty0:", SCE_O_WRONLY, 0, emuenv.vita_fs_path, "run_app"),
            open_file(emuenv.io, "tty0:", SCE_O_WRONLY, 0, emuenv.vita_fs_path, "run_app"),
        };
        emuenv.set_launch_uri(emuenv.cfg.launch_uri);
        start_sync_thread(emuenv);
        gxm::init_compat_mask(emuenv, main_thread->id); }, [&](KernelModule &module) {
        if (const ModuleStatus status = start_module(emuenv, module); !status && (module.flags & SCE_KERNEL_MODULE_FLAG_PRELOAD)) {
            LOG_ERROR("Failed to start preload module {}: {}", module.info.module_name, log_hex(status.error()));
            return false;
        }
        return true; }, [&](const ThreadStatePtr &main_thread) {
        const auto identity = emuenv.kernel.get_process_identity(main_thread->cpu->mem);
        if (!identity) {
            LOG_ERROR("Cannot dispatch process-create callbacks without a process identity");
            return;
        }
        schedule_proc_event_create_callback(emuenv, main_thread, identity->pid); });
    if (result == ProcessStartResult::MainModuleUnavailable)
        return ModuleLoadFailed;
    if (result == ProcessStartResult::MainThreadCreationFailed)
        return InitThreadFailed;
    if (result == ProcessStartResult::PreloadModuleStartFailed) {
        emuenv.main_thread_id = 0;
        return ModuleLoadFailed;
    }
    if (result == ProcessStartResult::MainThreadStartFailed) {
        emuenv.main_thread_id = 0;
        return RunThreadFailed;
    }

    return Success;
}

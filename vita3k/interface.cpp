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
#include <io/functions.h>
#include <io/vfs.h>
#include <kernel/state.h>
#include <lang/state.h>
#include <packages/functions.h>
#include <packages/pkg.h>
#include <packages/sce_types.h>
#include <packages/sfo.h>
#include <packages/vci.h>
#include <renderer/state.h>
#include <renderer/texture_cache.h>

#include <miniz.h>
#include <pugixml.hpp>

#include <modules/module_parent.h>
#include <string>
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

static bool is_nonpdrm(EmuEnvState &emuenv, const fs::path &output_path) {
    const auto app_license_path{ emuenv.vita_fs_path / "ux0/license" / emuenv.app_info.app_title_id / fmt::format("{}.rif", emuenv.app_info.app_content_id) };
    const auto is_patch_found_app_license = (emuenv.app_info.app_category == "gp") && fs::exists(app_license_path);
    if (fs::exists(output_path / "sce_sys/package/work.bin") || is_patch_found_app_license) {
        fs::path licpath = is_patch_found_app_license ? app_license_path : output_path / "sce_sys/package/work.bin";
        LOG_INFO("Decrypt layer: {}", output_path);
        if (!decrypt_install_nonpdrm(emuenv, licpath, output_path)) {
            LOG_ERROR("NoNpDrm installation failed, deleting data!");
            std::error_code error;
            fs_utils::remove_tree(output_path, error);
            if (error)
                LOG_WARN("Failed to remove {}: {}", output_path, error.message());
            return false;
        }
        return true;
    }

    return false;
}

static bool set_content_path(EmuEnvState &emuenv, const bool is_theme, fs::path &dest_path) {
    if (emuenv.app_info.app_title_id.empty()) {
        LOG_ERROR("param.sfo has no title ID, not installing it");
        return false;
    }

    const auto app_path = dest_path / "app" / emuenv.app_info.app_title_id;

    if (emuenv.app_info.app_category == "ac") {
        if (is_theme) {
            dest_path /= fs::path("theme") / emuenv.app_info.app_content_id;
            emuenv.app_info.app_title += " (Theme)";
        } else {
            emuenv.app_info.app_content_id = emuenv.app_info.app_content_id.substr(20);
            dest_path /= fs::path("addcont") / emuenv.app_info.app_title_id / emuenv.app_info.app_content_id;
            emuenv.app_info.app_title += " (DLC)";
        }
    } else if (emuenv.app_info.app_category.contains("gp")) {
        if (!fs::exists(app_path) || fs::is_empty(app_path)) {
            LOG_ERROR("Install app before patch");
            return false;
        }
        dest_path /= fs::path("patch") / emuenv.app_info.app_title_id;
        emuenv.app_info.app_title += " (Patch)";
    } else {
        dest_path = app_path;
        emuenv.app_info.app_title += " (App)";
    }

    return true;
}

static void set_theme_name(EmuEnvState &emuenv, const vfs::FileBuffer &buffer, const std::string &fallback_id_hint = {}) {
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
    emuenv.app_info.app_content_id = resolved_id;
    emuenv.app_info.app_title_id = resolved_id;
    emuenv.app_info.app_category = "theme";

    if (!title.empty()) {
        emuenv.app_info.app_title = title;
    } else if (emuenv.app_info.app_title.empty()) {
        emuenv.app_info.app_title = resolved_id;
    }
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
        if (!set_content_path(emuenv, is_theme, output_path))
            return false;
    } else if (is_theme) {
        set_theme_name(emuenv, theme, theme_root_name);
        output_path /= fs::path("theme") / emuenv.app_info.app_content_id;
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
                return true;
            }
        }
        fs_utils::remove_tree(output_path, error);
        if (error) {
            LOG_ERROR("Failed to remove {}: {}", output_path, error.message());
            return false;
        }
    }

    float file_progress = 0;
    float decrypt_progress = 0;

    const auto update_progress = [&]() {
        if (progress_callback)
            progress_callback({ {}, {}, { file_progress * 0.7f + decrypt_progress * 0.3f } });
    };

    // fs::create_directories asks the OS about every folder on the path even when it exists, which costs more
    // than writing a small file, so each folder is created once per content. It starts empty: a reinstall has
    // just removed output_path, so the first file at its root must create it again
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

    const auto num_files = static_cast<mz_uint>(entry_names.size());
    for (mz_uint i = 0; i < num_files; i++) {
        const std::string &m_filename = entry_names[i];
        if (m_filename.starts_with(content_path)) {
            file_progress = static_cast<float>(i) / num_files * 100.0f;
            update_progress();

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
        }
    }

    if (fs::exists(output_path / "sce_sys/package/") && emuenv.app_info.app_title_id.starts_with("PCS")) {
        update_progress();
        if (!is_nonpdrm(emuenv, output_path)) {
            LOG_ERROR("{} [{}] could not be decrypted, not installing it", emuenv.app_info.app_title, emuenv.app_info.app_title_id);
            remove_partial_install();
            return false;
        }
        decrypt_progress = 100.f;
    }
    if (!copy_path(output_path, emuenv.vita_fs_path, emuenv.app_info.app_title_id, emuenv.app_info.app_category))
        return false;

    update_progress();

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
    const auto sfo_path{ content_path / "sce_sys/param.sfo" };
    const auto theme_path{ content_path / "theme.xml" };
    vfs::FileBuffer buffer;

    const auto is_theme = fs::exists(theme_path);
    auto dst_path{ emuenv.vita_fs_path / "ux0" };
    if (fs_utils::read_data(sfo_path, buffer)) {
        if (!sfo::get_param_info(emuenv.app_info, buffer, emuenv.cfg.sys_lang)) {
            LOG_ERROR("{} is not a readable param.sfo, not installing it", fs_utils::path_to_utf8(sfo_path));
            return false;
        }
        if (!set_content_path(emuenv, is_theme, dst_path))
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
        set_theme_name(emuenv, buffer, fs_utils::path_to_utf8(content_path.filename()));
        dst_path /= fs::path("theme") / emuenv.app_info.app_title_id;
    } else {
        LOG_ERROR("Param.sfo file is missing in path", sfo_path);
        return false;
    }

    if (!fs_utils::copy_directory_contents(content_path, dst_path)) {
        LOG_ERROR("Failed to copy directory to: {}", dst_path);
        return false;
    }

    if (fs::exists(dst_path / "sce_sys/package/") && !is_nonpdrm(emuenv, dst_path))
        return false;

    if (!copy_path(dst_path, emuenv.vita_fs_path, emuenv.app_info.app_title_id, emuenv.app_info.app_category))
        return false;

    LOG_INFO("{} [{}] installed successfully!", emuenv.app_info.app_title, emuenv.app_info.app_title_id);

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

static void do_patches(MemState &mem, const Patches &patches, const SceKernelModuleInfo &sceKernelModuleInfo) {
    for (const auto &patch : patches) {
        if (patch.seg < MODULE_INFO_NUM_SEGMENTS) {
            auto &seg = sceKernelModuleInfo.segments[patch.seg];
            auto seg_ptr = seg.vaddr.cast<uint8_t>();
            if (seg_ptr) {
                LOG_INFO("Patching segment {} at offset 0x{:X} with {} values", patch.seg, patch.offset, patch.values.size());
                if (patch.offset + patch.values.size() <= seg.memsz) {
                    memcpy(seg_ptr.get(mem) + patch.offset, patch.values.data(), patch.values.size());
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
        emuenv.kernel.invalidate_jit_cache(address, size);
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
    const auto call_import = [&emuenv](CPUState &cpu, uint32_t nid, SceUID thread_id) {
        return ::call_import(emuenv, cpu, nid, thread_id);
    };
    emuenv.kernel.process_exit_callback = [&emuenv](int res, std::optional<AppLaunchRequest> relaunch) {
        emuenv.post_app_launch_request(relaunch.value_or(AppLaunchRequest{ .reason = AppLaunchReason::ProcessExit, .exit_code = res }));
    };
    if (!emuenv.kernel.init(emuenv.mem, call_import, emuenv.cfg.current_config.cpu_opt)) {
        LOG_WARN("Failed to init kernel!");
        return KernelInitFailed;
    }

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

    init_device_paths(emuenv.io);
    init_savedata_app_path(emuenv.io, emuenv.vita_fs_path);

    // Load param.sfo
    vfs::FileBuffer param_sfo;
    if (vfs::read_app_file(param_sfo, emuenv.vita_fs_path, emuenv.io.app_path, "sce_sys/param.sfo"))
        sfo::load(emuenv.sfo_handle, param_sfo);

    init_exported_vars(emuenv);
    init_app_memory(emuenv);

    // Load main executable
    if (!launch_request.self_path.empty()) {
        emuenv.self_path = launch_request.self_path;
    } else {
        emuenv.self_path = !emuenv.cfg.self_path.empty() ? emuenv.cfg.self_path : EBOOT_PATH;
    }

    emuenv.kernel.no_code_extras = emuenv.io.title_id == "PCSG00307";
    main_module_id = load_module(emuenv, "app0:" + emuenv.self_path, SCE_KERNEL_MODULE_FLAG_MAIN);

    if (main_module_id >= 0) {
        const auto module = emuenv.kernel.loaded_modules[main_module_id];
        LOG_INFO("Main executable {} ({}) loaded", module->info.module_name, emuenv.self_path);
        emuenv.kernel.auth_id = module->auth_id;
        emuenv.io.system_io = false;
        if (emuenv.kernel.self_auth_info) {
            const uint32_t level = get_self_access_level(*emuenv.kernel.self_auth_info);
            if (is_system_access_level(level))
                emuenv.io.system_io = true;
            else if (level != 0x10 && level != 0x20)
                LOG_WARN("Unsupported SELF access level {}, using game IO permissions", log_hex(level));
        } else if (const auto level = get_homebrew_access_level(module->auth_id)) {
            // HENkaku gives an unsigned homebrew these levels
            emuenv.io.system_io = is_system_access_level(*level);
        } else {
            LOG_WARN("SELF capabilities unavailable, using game IO permissions");
        }
        emuenv.io.game_level = !emuenv.io.system_io && emuenv.kernel.auth_id != UNSAFE_HOMEBREW_AUTH_ID;
        // The main module runs from the main thread, its start only links it
        if (const ModuleStatus status = start_module(emuenv, *module); !status) {
            LOG_ERROR("Failed to link main executable {}: {}", module->info.module_name, log_hex(status.error()));
            return ModuleLoadFailed;
        }
        uint32_t module_nid = 0;
        {
            const std::lock_guard<std::mutex> guard(emuenv.kernel.export_nids_mutex);
            for (const auto &[nid, uid] : emuenv.kernel.module_uid_by_nid) {
                if (uid == static_cast<uint32_t>(main_module_id))
                    module_nid = nid;
            }
        }
        LOG_INFO("Main executable NID: {} (for the NID attribute of a patch)", fmt::format("0x{:08X}", module_nid));

        const std::string bin = "app0:" + emuenv.self_path;
        Patches patches = get_patches(emuenv.patch_path, emuenv.io.title_id, bin);
        const Patches xml_patches = get_xml_patches(emuenv.patch_path, emuenv.io.title_id, bin, emuenv.app_info.app_version, module_nid);
        patches.insert(patches.end(), xml_patches.begin(), xml_patches.end());
        if (!patches.empty())
            do_patches(emuenv.mem, patches, module->info);
        load_cheats(emuenv, module->info);
    } else
        return FileNotFound;
    // Set self name from self path, can contain folder, get file name only
    emuenv.self_name = fs_utils::path_to_utf8(fs::path(emuenv.self_path).filename());

    // get list of preload modules
    SceUInt32 process_preload_disabled = 0;
    auto process_param = emuenv.kernel.process_param.get(emuenv.mem);
    if (process_param) {
        auto preload_disabled_ptr = Ptr<SceUInt32>(process_param->process_preload_disabled);
        if (preload_disabled_ptr) {
            process_preload_disabled = *preload_disabled_ptr.get(emuenv.mem);
        }
    }
    const auto module_app_path{ emuenv.vita_fs_path / "ux0/app" / emuenv.io.app_path / "sce_module" };

    std::vector<std::string> lib_load_list = {};
    // todo: check if module is imported
    auto add_preload_module = [&](uint32_t code, const std::string &name, bool load_from_app) {
        if ((process_preload_disabled & code) == 0) {
            if (is_lle_module(name, emuenv)) {
                const auto module_name_file = fmt::format("{}.suprx", name);
                if (load_from_app && fs::exists(module_app_path / module_name_file))
                    lib_load_list.emplace_back(fmt::format("app0:sce_module/{}", module_name_file));
                else if (fs::exists(emuenv.vita_fs_path / "vs0/sys/external" / module_name_file))
                    lib_load_list.emplace_back(fmt::format("vs0:sys/external/{}", module_name_file));
            }
        }
    };
    lib_load_list.emplace_back("os0:kd/bootimage.skprx");
    lib_load_list.emplace_back("os0:kd/sysmodule.skprx");
    add_preload_module(0x00010000, "libc", true);
    add_preload_module(0x00020000, "libdbg", false);
    add_preload_module(0x00080000, "libshellsvc", false);
    add_preload_module(0x00100000, "libcdlg", false);
    add_preload_module(0x00200000, "libfios2", true);
    add_preload_module(0x00400000, "apputil", false);
    add_preload_module(0x00800000, "libSceFt2", false);
    add_preload_module(0x01000000, "libpvf", false);
    add_preload_module(0x02000000, "libperf", false); // if DEVELOPMENT_MODE dipsw is set

    for (const auto &module_path : lib_load_list) {
        // The kernel modules aren't preload modules of the process
        const uint16_t flags = module_path.starts_with("os0:kd/") ? 0 : SCE_KERNEL_MODULE_FLAG_PRELOAD;
        auto res = load_module(emuenv, module_path, flags);
        LOG_ERROR_IF(res < 0, "Failed to load preloaded module: {}. Ignoring this error.", module_path);
    }

    // Load taiHEN plugins configured for this title
    load_taihen_plugins_for_title(emuenv, emuenv.io.title_id);

    return Success;
}

void toggle_texture_replacement(EmuEnvState &emuenv) {
    emuenv.cfg.current_config.import_textures = !emuenv.cfg.current_config.import_textures;
    emuenv.renderer->get_texture_cache()->set_replacement_state(emuenv.cfg.current_config.import_textures, emuenv.cfg.current_config.export_textures, emuenv.cfg.current_config.export_as_png);
}

std::vector<uint32_t> get_current_app_frame(EmuEnvState &emuenv, uint32_t &width, uint32_t &height) {
    // Dump the current frame from the emulator display
    std::vector<uint32_t> frame = emuenv.renderer->dump_frame(emuenv.display, width, height);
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
        std::string message = fmt::format(fmt::runtime(lang::get(lang::str::load_app_failed_msg)), emuenv.vita_fs_path / "ux0/app" / emuenv.io.app_path / emuenv.self_path);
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
    auto entry_point = emuenv.kernel.loaded_modules[main_module_id]->info.start_entry;
    auto process_param = emuenv.kernel.process_param.get(emuenv.mem);

    SceInt32 priority = SCE_KERNEL_DEFAULT_PRIORITY_USER;
    SceInt32 stack_size = SCE_KERNEL_STACK_SIZE_USER_MAIN;
    SceInt32 affinity = SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT;
    if (process_param) {
        auto priority_ptr = Ptr<int32_t>(process_param->main_thread_priority);
        if (priority_ptr) {
            priority = *priority_ptr.get(emuenv.mem);
        }

        // A size of 0 keeps the default
        auto stack_size_ptr = Ptr<int32_t>(process_param->main_thread_stacksize);
        if (stack_size_ptr && *stack_size_ptr.get(emuenv.mem)) {
            stack_size = *stack_size_ptr.get(emuenv.mem);
        }

        auto affinity_ptr = Ptr<SceInt32>(process_param->main_thread_cpu_affinity_mask);
        if (affinity_ptr) {
            affinity = *affinity_ptr.get(emuenv.mem);
        }
    }
    // A main thread without its own affinity runs on every user core and reports them all
    if (affinity == SCE_KERNEL_THREAD_CPU_AFFINITY_MASK_DEFAULT)
        affinity = SCE_KERNEL_CPU_MASK_USER_ALL;
    const auto main_thread = emuenv.kernel.create_thread(emuenv.mem, emuenv.io.title_id, entry_point, priority, affinity, stack_size, 0);
    if (!main_thread) {
        LOG_ERROR("Failed to init main thread.");
        return InitThreadFailed;
    }
    emuenv.main_thread_id = (*main_thread)->id;

    // Before any guest code runs
    emuenv.io.stdio_fds = {
        open_file(emuenv.io, "tty0:", SCE_O_RDONLY, 0, emuenv.vita_fs_path, "run_app"),
        open_file(emuenv.io, "tty0:", SCE_O_WRONLY, 0, emuenv.vita_fs_path, "run_app"),
        open_file(emuenv.io, "tty0:", SCE_O_WRONLY, 0, emuenv.vita_fs_path, "run_app"),
    };

    // Before any guest code runs, module_start functions included, since they can read it too
    emuenv.set_launch_uri(emuenv.cfg.launch_uri);

    // Before any guest code runs, since it may wait for a vblank or register a vblank callback
    start_sync_thread(emuenv);

    // Before any guest code runs
    gxm::init_compat_mask(emuenv, (*main_thread)->id);

    // Run `module_start` export (entry point) of loaded libraries. A start can unload its module, so
    // the modules are listed first. A preload module whose start fails ends the launch.
    std::vector<SceKernelModulePtr> libraries;
    for (const auto &[_, module] : emuenv.kernel.loaded_modules) {
        if (module->info.modid != main_module_id)
            libraries.push_back(module);
    }
    for (const SceKernelModulePtr &module : libraries) {
        if (const ModuleStatus status = start_module(emuenv, *module); !status && (module->flags & SCE_KERNEL_MODULE_FLAG_PRELOAD)) {
            LOG_ERROR("Failed to start preload module {}: {}", module->info.module_name, log_hex(status.error()));
            return ModuleLoadFailed;
        }
    }

    SceKernelThreadOptParam param{ 0, 0 };
    std::vector<std::string> cfg_args;
    const auto *args = &launch_request.argv;
    if (args->empty() && !emuenv.cfg.app_args.empty()) {
        cfg_args = split(emuenv.cfg.app_args, ",\\s+");
        args = &cfg_args;
    }
    if (!args->empty()) {
        // why is this flipped
        std::vector<uint8_t> buf;
        for (const auto &arg : *args)
            buf.insert(buf.end(), arg.c_str(), arg.c_str() + arg.size() + 1);
        auto arr = Ptr<uint8_t>(alloc(emuenv.mem, static_cast<uint32_t>(buf.size()), "arg"));
        memcpy(arr.get(emuenv.mem), buf.data(), buf.size());
        param.size = static_cast<SceSize>(buf.size());
        param.attr = arr.address();
    }
    if ((*main_thread)->start(param.size, Ptr<void>(param.attr)) < 0) {
        LOG_ERROR("Failed to run main thread.");
        return RunThreadFailed;
    }

    return Success;
}

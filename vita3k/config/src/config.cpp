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

#include <config/functions.h>
#include <config/state.h>
#include <config/version.h>
#include <input/physical_key.h>
#include <yaml-cpp/yaml.h>

#include <util/fs.h>
#include <util/log.h>
#include <util/string_utils.h>
#ifdef TRACY_ENABLE
#include <util/tracy_module_utils.h>
#endif
#include <util/vector_utils.h>

#include <CLI11.hpp>

#include <algorithm>
#include <cctype>
#include <exception>
#include <iostream>
#include <map>
#include <system_error>
#include <vector>

namespace config {
static bool is_numeric_scalar(const YAML::Node &node) {
    if (!node.IsDefined() || !node.IsScalar())
        return false;

    const std::string value = node.Scalar();
    if (value.empty())
        return false;

    return std::ranges::all_of(value, [](const unsigned char c) {
        return std::isdigit(c) != 0;
    });
}
} // namespace config

namespace YAML {

template <>
struct convert<input::PhysicalKeyCode> {
    static Node encode(const input::PhysicalKeyCode &rhs) {
        Node node;
        node = rhs == input::PhysicalKeyCode::Unbound
            ? std::string("Unbound")
            : std::string(input::physical_key_code_name(rhs));
        return node;
    }

    static bool decode(const Node &node, input::PhysicalKeyCode &rhs) {
        if (!node.IsScalar())
            return false;

        const std::string value = node.Scalar();
        if (value.empty() || value == "Unbound" || config::is_numeric_scalar(node)) {
            rhs = input::PhysicalKeyCode::Unbound;
            return true;
        }

        rhs = input::physical_key_from_code_name(value);
        if (rhs == input::PhysicalKeyCode::Unbound)
            LOG_WARN("Unknown physical keyboard binding '{}'; falling back to Unbound.", value);

        return true;
    }
};

} // namespace YAML

namespace config {

static void sync_update_preferences(Config &self) {
    self.check_for_updates = self.check_for_updates_mode != static_cast<int>(UPDATE_STARTUP_OFF);
}

// Update the members of the Config object based on the YAML node.
// Use this function when the YAML file is updated before the members.
static void update_members(Config &self, const YAML::Node &p_yaml_node) {
#define UPDATE_MEMBERS(option_type, option_name, option_default, member_name) \
    if (p_yaml_node[option_name].IsDefined()) {                               \
        self.member_name = p_yaml_node[option_name].as<option_type>();        \
    } else {                                                                  \
        self.member_name = option_default;                                    \
    }

    CONFIG_LIST(UPDATE_MEMBERS)
#undef UPDATE_MEMBERS

    if (!p_yaml_node["check-for-updates-mode"].IsDefined() && p_yaml_node["check-for-updates"].IsDefined()) {
        self.check_for_updates_mode = p_yaml_node["check-for-updates"].as<bool>()
            ? static_cast<int>(UPDATE_STARTUP_PROMPT)
            : static_cast<int>(UPDATE_STARTUP_OFF);
    }

    sync_update_preferences(self);
#ifdef TRACY_ENABLE
    tracy_module_utils::cleanup(self.tracy_advanced_profiling_modules);
    tracy_module_utils::load_from(self.tracy_advanced_profiling_modules);
#endif
}

static bool has_legacy_keyboard_bindings(const YAML::Node &yaml_node) {
    bool legacy_keyboard_bindings = false;

#define CHECK_LEGACY_KEYBOARD_BINDINGS(option_type, option_name, option_default, member_name) \
    if (is_numeric_scalar(yaml_node[option_name]))                                            \
        legacy_keyboard_bindings = true;

    CONFIG_KEYBOARD(CHECK_LEGACY_KEYBOARD_BINDINGS)
#undef CHECK_LEGACY_KEYBOARD_BINDINGS

    return legacy_keyboard_bindings;
}

static void update_members(Config &self, const Config &rhs) {
#define UPDATE_MEMBERS(option_type, option_name, option_default, member_name) \
    self.member_name = rhs.member_name;

    CONFIG_LIST(UPDATE_MEMBERS)
#undef UPDATE_MEMBERS
    sync_update_preferences(self);
#ifdef TRACY_ENABLE
    tracy_module_utils::cleanup(self.tracy_advanced_profiling_modules);
    tracy_module_utils::load_from(self.tracy_advanced_profiling_modules);
#endif
}

// Perform comparisons with optional settings
static void check_members(Config &self, const Config &rhs) {
    if (rhs.content_path.has_value())
        self.content_path = rhs.content_path;
    if (rhs.run_app_path.has_value())
        self.run_app_path = rhs.run_app_path;
    if (rhs.recompile_shader_path.has_value())
        self.recompile_shader_path = rhs.recompile_shader_path;
    if (rhs.delete_title_id.has_value())
        self.delete_title_id = rhs.delete_title_id;
    if (rhs.pkg_path.has_value())
        self.pkg_path = rhs.pkg_path;
    if (rhs.pkg_zrif.has_value())
        self.pkg_zrif = rhs.pkg_zrif;

    if (!rhs.config_path.empty())
        self.config_path = rhs.config_path;

    self.overwrite_config = rhs.overwrite_config;
    self.load_config = rhs.load_config;
    self.fullscreen = rhs.fullscreen;
    self.console = rhs.console;
    self.frontend = rhs.frontend;
    self.app_args = rhs.app_args;
    self.launch_uri = rhs.launch_uri;
    self.load_app_list = rhs.load_app_list;
    self.self_path = rhs.self_path;
}

static YAML::Node get(const Config &self);

// Merge two Config nodes, respecting both options and preferring the left-hand side
static void merge(Config &self, const Config &rhs) {
    bool init = false;
    if (get(rhs) == get(Config{})) {
        init = true;
    }

    // if (log_imports != rhs.log_imports && (init || rhs.log_imports != false))
#define COMBINE_INDIVIDUAL(option_type, option_name, option_default, member_name)           \
    if (self.member_name != rhs.member_name && (init || rhs.member_name != option_default)) \
        self.member_name = rhs.member_name;

    CONFIG_INDIVIDUAL(COMBINE_INDIVIDUAL)
#undef COMBINE_INDIVIDUAL

#define COMBINE_VECTOR(option_type, option_name, option_default, member_name)      \
    if (self.member_name != rhs.member_name && (init || !rhs.member_name.empty())) \
        vector_utils::merge_vectors(self.member_name, rhs.member_name);

    CONFIG_VECTOR(COMBINE_VECTOR)
#undef COMBINE_VECTOR

    check_members(self, rhs);
    sync_update_preferences(self);
}

// Generate a YAML node based on the current values of the members.
static YAML::Node get(const Config &self) {
    YAML::Node out;

#define GEN_VALUES(option_type, option_name, option_default, member_name) \
    out[option_name] = self.member_name;

    CONFIG_LIST(GEN_VALUES)
#undef GEN_VALUES

    out.remove("check-for-updates");

    return out;
}

// Load a function to the node network, and then update the members
static bool load_new_config(Config &self, const fs::path &path) {
    std::ifstream fin(path);
    YAML::Node yaml_node = YAML::Load(fin);
    const bool legacy_keyboard_bindings = has_legacy_keyboard_bindings(yaml_node);
    update_members(self, yaml_node);
    return legacy_keyboard_bindings;
}

static std::string transform_installed_app_id(std::string &value, const fs::path &installed_apps_path) {
    std::vector<std::string> installed_apps;
    std::error_code err{};
    const bool installed_apps_path_exists = fs::exists(installed_apps_path, err);
    if (err)
        return "Failed to inspect installed apps directory: " + err.message();

    if (installed_apps_path_exists) {
        fs::directory_iterator it{ installed_apps_path, err };
        if (err)
            return "Failed to open installed apps directory: " + err.message();

        while (it != fs::directory_iterator{}) {
            const auto app_path = it->path();
            if (!app_path.empty()) {
                const bool is_app_directory = fs::is_directory(app_path, err);
                if (err == std::errc::no_such_file_or_directory)
                    err.clear();
                else if (err)
                    return "Failed to inspect installed app directory: " + err.message();
                const auto app_name{ app_path.filename().string() };
                if (is_app_directory && !app_name.ends_with("_dec"))
                    installed_apps.push_back(app_name);
            }

            it.increment(err);
            if (err)
                return "Failed to scan installed apps directory: " + err.message();
        }
    }

    for (const auto &app : installed_apps) {
        if (app == value)
            return {};
    }

    const auto key = string_utils::toupper(value);
    const std::string *matched_app = nullptr;
    for (const auto &app : installed_apps) {
        if (string_utils::toupper(app) != key)
            continue;
        if (matched_app)
            return "Ambiguous installed app ID " + value + ", use the exact directory name";
        matched_app = &app;
    }

    if (!matched_app)
        return "No installed app matches " + value;

    value = *matched_app;
    return {};
}

static std::string transform_installed_app_path(std::string &value, const fs::path &vita_fs_path) {
    const auto separator = value.find(':');
    if (separator == std::string::npos)
        return transform_installed_app_id(value, vita_fs_path / "ux0" / "app");

    if (value == "vs0:vsh/shell") {
        std::error_code error;
        const bool exists = fs::is_regular_file(vita_fs_path / "vs0" / "vsh" / "shell" / "shell.self", error);
        if (error)
            return "Failed to inspect shell executable: " + error.message();
        return exists ? std::string{} : "Shell executable not found";
    }

    if (value == "vs0:vsh/initialsetup") {
        std::error_code error;
        const bool exists = fs::is_regular_file(vita_fs_path / "vs0" / "vsh" / "initialsetup" / "initialsetup.self", error);
        if (error)
            return "Failed to inspect Initial Setup executable: " + error.message();
        return exists ? std::string{} : "Initial Setup executable not found";
    }

    const std::string device = value.substr(0, separator);
    const std::string prefix = device + ":app/";
    if ((device != "ux0" && device != "vs0" && device != "pd0") || !value.starts_with(prefix))
        return "Expected an application path such as ux0:app/TITLE_ID or vs0:app/TITLE_ID";

    std::string app_id = value.substr(prefix.size());
    if (app_id.empty() || app_id == "." || app_id == ".." || app_id.find_first_of("/\\:") != std::string::npos)
        return "Invalid application path " + value;
    const auto error = transform_installed_app_id(app_id, vita_fs_path / device / "app");
    if (!error.empty())
        return error;
    value = prefix + app_id;
    return {};
}

static fs::path check_path(const fs::path &output_path) {
    if (output_path.filename() != "config.yml") {
        if (!output_path.has_extension()) // assume it is a folder
            return output_path / "config.yml";
        if (output_path.extension() != ".yml")
            return "";
    }
    return output_path;
}

void reset_keyboard_bindings(Config &cfg) {
    const Config defaults{};

#define RESET_KEYBOARD_BINDING(option_type, option_name, option_default, member_name) \
    cfg.member_name = defaults.member_name;

    CONFIG_KEYBOARD(RESET_KEYBOARD_BINDING)
#undef RESET_KEYBOARD_BINDING
}

static ExitCode parse(Config &cfg, const fs::path &load_path, const fs::path &root_vita_fs_path) {
    const auto loaded_path = check_path(load_path);
    if (loaded_path.empty() || !fs::exists(loaded_path)) {
        LOG_ERROR("Config file input path invalid (did you name the extension \".yml\"?)");
        return FileNotFound;
    }

    try {
        if (load_new_config(cfg, loaded_path)) {
            reset_keyboard_bindings(cfg);
            LOG_INFO("Legacy numeric keyboard binding config detected; keyboard bindings were reset to physical defaults.");
        }
    } catch (YAML::Exception &exception) {
        LOG_ERROR("Config file can't be loaded: Error: {}", exception.what());
        return FileNotFound;
    }

    if (cfg.vita_fs_path.empty())
        cfg.set_vita_fs_path(root_vita_fs_path);
    else {
        std::error_code err{};
        if (cfg.get_vita_fs_path() != root_vita_fs_path && !fs::exists(cfg.get_vita_fs_path(), err)) {
            if (err)
                LOG_ERROR("Cannot check Vita FS path {}: {}", cfg.vita_fs_path, err.message());
            else
                LOG_ERROR("Cannot find Vita FS path: {}", cfg.vita_fs_path);
            return InvalidApplicationPath;
        }
    }

    return Success;
}

ExitCode serialize_config(Config &cfg, const fs::path &output_path) {
    const auto output = check_path(output_path);
    if (output.empty())
        return InvalidApplicationPath;
    fs::create_directories(output.parent_path());

    auto out_node = get(cfg);

    YAML::Emitter emitter;
    emitter << YAML::BeginDoc;
    emitter << out_node;
    emitter << YAML::EndDoc;

    std::ofstream fo(output);
    if (!fo) {
        return InvalidApplicationPath;
    }

    fo << emitter.c_str();
    fo.close();

    return Success;
}

ExitCode init_config(Config &cfg, int argc, char **argv, const Root &root_paths, bool portable) {
    // Always generate the default configuration file
    Config command_line{};
    // Load config path configuration by default; otherwise, move the default to the config path
    if (fs::exists(check_path(root_paths.get_config_path()))) {
        parse(cfg, root_paths.get_config_path(), root_paths.get_vita_fs_path());
    } else {
        serialize_config(command_line, check_path(root_paths.get_config_path()));
    }

    // Declare all options
    CLI::App app{ "Vita3K Command Line Interface" }; // "--help,-h" is automatically generated
#ifdef _WIN32
    // Elsewhere this would take absolute paths for options
    app.allow_windows_style_options();
#endif
    app.allow_extras();
    app.enabled_by_default();
    app.get_formatter()->column_width(38);

    // clang-format off
    const auto ver = app.add_flag("--version,-v", "Print the version string")
        ->group("Options");

    // Positional options
    app.add_option("content-path", command_line.content_path, "Path to the app with a .vpk/.zip extension or folder of content to install & run")
        ->default_str({});

    // Grouped options
    auto input = app.add_option_group("Input", "Special options for Vita3K");
    input->add_flag("--console,-z", command_line.console, "Start the emulator in console mode.")
       ->default_val(false)->group("Input");
    input->add_option("--app-args,-Z", command_line.app_args, "Argument for app, use ', ' to separate arguments.")
        ->default_str("")->group("Input");
    input->add_option("--launch-uri", command_line.launch_uri, "URI the app gets from sceAppMgrGetAppParam, as if another app launched it with it, like psgm:play?titleid=PCSA00000&arg=1")
        ->default_str("")->group("Input");
    input->add_option("--load-app-list,-a", command_line.load_app_list, "Starts the emulator with load app list.")
       ->default_val(false)->group("Input");
    const std::map<std::string, Frontend> frontends{ { "qt", Frontend::qt }, { "imgui", Frontend::imgui }, { "sdl", Frontend::sdl } };
    input->add_option("--frontend", command_line.frontend, "Frontend to use: qt for the configured full interface, imgui to force ImGui, or sdl for a basic SDL game selector (or directly run the app given by -r)")
        ->transform(CLI::CheckedTransformer(frontends, CLI::ignore_case))->default_str("qt")->group("Input");
    input->add_option("--self,-S", command_line.self_path, "Path to the self to run inside Title ID")
        ->default_str("eboot.bin")->group("Input");
    // -r and -d are matched to an installed app once the configuration is loaded, since -c may change the Vita FS path
    const auto run_app_option = input->add_option("--installed-path,-r", command_line.run_app_path, "Installed app ID or device path to run (e.g. vs0:app/NPXS10015)")
        ->default_str({})->group("Input");
    input->add_option("--recompile-shader,-s", command_line.recompile_shader_path, "Recompile the given PS Vita shader (GXP format) to SPIR_V / GLSL and quit")
        ->default_str({})->group("Input");
    const auto delete_app_option = input->add_option("--deleted-id,-d", command_line.delete_title_id, "Title ID of installed app to delete")
        ->default_str({})->group("Input");
    input->add_option("--firmware", command_line.pup_path, "Path to the firmware file (.pup extension) to install");
    auto input_pkg = input->add_option("--pkg", command_line.pkg_path, "Path to the app file (.pkg extension) to install")
        ->default_str({})->group("Input");
    auto input_zrif = input->add_option("--zrif", command_line.pkg_zrif, "zrif to decode the app (base64 format)")
        ->default_str({})->group("Input");
    input_pkg->needs(input_zrif);
    input_zrif->needs(input_pkg);

    auto config = app.add_option_group("Configuration", "Modify Vita3K's config.yml file");
    config->add_flag("--archive-log,-A", command_line.archive_log, "Make a duplicate of the log file with TITLE_ID and Game ID as title")
        ->group("Logging");
    const auto backend_option = config->add_option("--backend-renderer,-B", command_line.backend_renderer, "Renderer backend to use")
        ->ignore_case()->check(CLI::IsMember(std::set<std::string>{ "OpenGL", "Vulkan" }))->group("Vita Emulation");
    config->add_flag("--color-surface-debug,-C", command_line.color_surface_debug, "Save color surfaces")
        ->group("Vita Emulation");
    config->add_option("--config-location,-c", command_line.config_path, "Get a configuration file from a given location. If a filename is given, it must end with \".yml\", otherwise it will be assumed to be a directory. \nDefault loaded: <Vita3K>/config.yml \nDefaults: <Vita3K>/data/config/default.yml")
        ->group("YML");
    config->add_flag("!--keep-config,!-w", command_line.overwrite_config, "Do not modify the configuration file after loading.")
        ->group("YML");
    config->add_flag("--load-config,-f", command_line.load_config, "Load a configuration file. Setting --keep-config with this option preserves the configuration file.")
        ->group("YML");
    config->add_flag("--fullscreen,-F", command_line.fullscreen, "Start the emulator in fullscreen mode.")
        ->group("YML");

    std::vector<std::string> lle_modules{};
    config->add_option("--lle-modules,-m", lle_modules, "Load given (decrypted) OS modules from disk.\nSeparate by commas to specify multiple modules. Full path and extension should not be included, the following are assumed: vs0:sys/external/<name>.suprx\nExample: --lle-modules libscemp4,libngs")
        ->group("Modules");
    config->add_option("--log-level,-l", command_line.log_level, "Logging level:\nTRACE = 0\nDEBUG = 1\nINFO = 2\nWARN = 3\nERROR = 4\nCRITICAL = 5\nOFF = 6")
        ->check(CLI::Range( 0, 6 ))->group("Logging");
    config->add_flag("--log-active-shaders", command_line.log_active_shaders, "Log Active Shaders")
        ->group("Logging");
    config->add_flag("--log-uniforms,-U", command_line.log_uniforms, "Log Uniforms")
        ->group("Logging");
    // clang-format on

    // Parse the inputs
    try {
        app.parse(argc, argv);
    } catch (CLI::ParseError &e) {
        if (e.get_exit_code() != 0) {
            std::cout << "CLI parsing error: " << e.what() << "\n";
            return InitConfigFailed;
        }
    }

    // merge() treats default values as unset, so remember an explicit request for the default backend
    std::optional<std::string> cli_backend_renderer;
    if (backend_option->count() > 0)
        cli_backend_renderer = command_line.backend_renderer;

    if (!app.get_help_ptr()->empty()) {
        std::cout << app.help() << std::endl;
        return QuitRequested;
    }
    if (!ver->empty()) {
        std::cout << window_title << std::endl;
        return QuitRequested;
    }

    if (command_line.recompile_shader_path.has_value()) {
        cfg.recompile_shader_path = std::move(command_line.recompile_shader_path);
        return QuitRequested;
    }
    if (command_line.load_config || command_line.config_path != root_paths.get_config_path()) {
        if (command_line.config_path.empty()) {
            command_line.config_path = root_paths.get_config_path();
        } else {
            if (parse(command_line, command_line.config_path, root_paths.get_vita_fs_path()) != Success)
                return InitConfigFailed;
        }
    }

    if (cfg.console && (cfg.run_app_path || !cfg.content_path)) {
        LOG_ERROR("Command line version only supports .vpk for now.");
        return InitConfigFailed;
    }

    // Get LLE modules from the command line, otherwise get the modules from the YML file
    if (!lle_modules.empty()) {
        if (command_line.load_config) {
            command_line.lle_modules = vector_utils::merge_vectors(command_line.lle_modules, lle_modules);
        } else {
            command_line.lle_modules = std::move(lle_modules);
        }
    }

    // Merge configurations
    merge(cfg, command_line);
    if (cli_backend_renderer)
        cfg.backend_renderer = *cli_backend_renderer;
    // In portable mode, override the VitaFS path to be within the portable directory
    if (portable || cfg.vita_fs_path.empty())
        cfg.set_vita_fs_path(root_paths.get_vita_fs_path());

    // Only now is the Vita FS path the one the app will use, so the title IDs are matched against it
    const auto installed_apps_path{ cfg.get_vita_fs_path() / "ux0/app" };
    const std::array installed_app_options{
        std::pair{ run_app_option, &cfg.run_app_path },
        std::pair{ delete_app_option, &cfg.delete_title_id },
    };
    for (const auto &[option, app_id] : installed_app_options) {
        if (!app_id->has_value())
            continue;
        const auto error = option == run_app_option
            ? transform_installed_app_path(**app_id, cfg.get_vita_fs_path())
            : transform_installed_app_id(**app_id, installed_apps_path);
        if (!error.empty()) {
            std::cout << "CLI parsing error: " << option->get_name() << ": " << error << "\n";
            return InitConfigFailed;
        }
    }

    // These act on the Vita FS path of the configuration given with -c too, and quit before it is saved
    if (cfg.delete_title_id.has_value())
        return QuitRequested;
    if (command_line.pup_path.has_value()) {
        cfg.pup_path = std::move(command_line.pup_path);
        return QuitRequested;
    }
    if (cfg.pkg_path.has_value() && cfg.pkg_zrif.has_value())
        return QuitRequested;

    if (!cfg.console) {
        LOG_INFO_IF(cfg.load_config, "Custom configuration file loaded successfully.");

        logging::set_level(static_cast<spdlog::level::level_enum>(cfg.log_level));

        LOG_INFO_IF(cfg.content_path, "input-content-path: {}", cfg.content_path->string());
        LOG_INFO_IF(cfg.run_app_path, "input-installed-path: {}", *cfg.run_app_path);
        LOG_INFO_IF(cfg.log_active_shaders, "log-active-shaders: enabled");
        LOG_INFO_IF(cfg.log_uniforms, "log-uniforms: enabled");
    }
    // Save any changes made in command-line arguments
    if (cfg.overwrite_config || !fs::exists(check_path(cfg.config_path))) {
        if (serialize_config(cfg, cfg.config_path) != Success)
            return InitConfigFailed;
    }

    return Success;
}

} // namespace config

Config &Config::operator=(Config &&rhs) noexcept {
    config::check_members(*this, rhs);
    config::update_members(*this, rhs);
    return *this;
}

Config &Config::operator=(const Config &rhs) noexcept {
    if (this != &rhs) {
        config::check_members(*this, rhs);
        config::update_members(*this, rhs);
    }
    return *this;
}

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

#include <sdl/functions.h>

#include <app/functions.h>
#include <app/session_controller.h>
#include <archive.h>
#include <config/state.h>
#include <ctrl/functions.h>
#include <ctrl/state.h>
#include <display/state.h>
#include <emuenv/state.h>
#include <ime/functions.h>
#include <interface.h>
#include <motion/event_handler.h>
#include <packages/functions.h>
#include <packages/license.h>
#include <packages/pkg.h>
#include <packages/sfo.h>
#include <renderer/state.h>
#include <touch/functions.h>
#include <touch/state.h>
#include <util/fs.h>
#include <util/log.h>
#include <util/string_utils.h>

#include <SDL3/SDL.h>

namespace sdl {

std::set<input::PhysicalKeyCode> pressed_keys;
std::vector<fs::path> pending_drop_files;

input::PhysicalKeyCode physical_key_from_scancode(SDL_Scancode scancode) {
    if (scancode <= SDL_SCANCODE_UNKNOWN || scancode >= SDL_SCANCODE_COUNT)
        return input::PhysicalKeyCode::Unbound;

    return static_cast<input::PhysicalKeyCode>(0x00070000u | static_cast<uint32_t>(scancode));
}

input::PhysicalKeyCode physical_key_from_event(const SDL_KeyboardEvent &event) {
    auto scancode = event.scancode;
    if (scancode == SDL_SCANCODE_UNKNOWN && event.key != SDLK_UNKNOWN)
        scancode = SDL_GetScancodeFromKey(event.key, nullptr);
    return physical_key_from_scancode(scancode);
}

uint32_t button_from_physical_key(const EmuEnvState &emuenv, input::PhysicalKeyCode key) {
    const auto &cfg = emuenv.cfg;
    if (key == cfg.keyboard_button_up || key == cfg.keyboard_button_up_alt)
        return SCE_CTRL_UP;
    if (key == cfg.keyboard_button_right || key == cfg.keyboard_button_right_alt)
        return SCE_CTRL_RIGHT;
    if (key == cfg.keyboard_button_down || key == cfg.keyboard_button_down_alt)
        return SCE_CTRL_DOWN;
    if (key == cfg.keyboard_button_left || key == cfg.keyboard_button_left_alt)
        return SCE_CTRL_LEFT;
    if (key == cfg.keyboard_button_l1 || key == cfg.keyboard_button_l1_alt)
        return SCE_CTRL_L1;
    if (key == cfg.keyboard_button_r1 || key == cfg.keyboard_button_r1_alt)
        return SCE_CTRL_R1;
    if (key == cfg.keyboard_button_triangle || key == cfg.keyboard_button_triangle_alt)
        return SCE_CTRL_TRIANGLE;
    if (key == cfg.keyboard_button_square || key == cfg.keyboard_button_square_alt)
        return SCE_CTRL_SQUARE;
    if (key == cfg.keyboard_button_circle || key == cfg.keyboard_button_circle_alt)
        return SCE_CTRL_CIRCLE;
    if (key == cfg.keyboard_button_cross || key == cfg.keyboard_button_cross_alt)
        return SCE_CTRL_CROSS;
    if (key == cfg.keyboard_button_psbutton || key == cfg.keyboard_button_psbutton_alt)
        return SCE_CTRL_PSBUTTON;
    return 0;
}

void update_keyboard_state(EmuEnvState &emuenv, input::PhysicalKeyCode key, bool pressed) {
    if (key == input::PhysicalKeyCode::Unbound)
        return;

    if (pressed)
        pressed_keys.insert(key);
    else
        pressed_keys.erase(key);
    ::update_keyboard_state(emuenv, [](input::PhysicalKeyCode held_key) {
        return pressed_keys.contains(held_key);
    });
}

bool is_license_file(const fs::path &path) {
    const auto extension = string_utils::tolower(path.extension().string());
    return extension == ".bin" || extension == ".rif" || path.filename() == "work.bin";
}

void process_dropped_firmware(EmuEnvState &emuenv, const fs::path &drop_file, EventResult &result) {
    const std::string fw_version = install_pup(emuenv.vita_fs_path, drop_file);
    if (!fw_version.empty()) {
        LOG_INFO("Firmware {} installed successfully!", fw_version);
        result.firmware_updated = true;
    }
}

static void update_installed_app(EmuEnvState &emuenv, const std::string &title_id, const std::string &category) {
    if (title_id.empty() || (category.find("gd") == std::string::npos && category.find("gp") == std::string::npos))
        return;

    app::update_app(emuenv, app::read_app_info(emuenv, title_id));
}

void process_dropped_files(EmuEnvState &emuenv, const std::vector<fs::path> &drop_files) {
    std::vector<bool> handled(drop_files.size(), false);
    for (size_t i = 0; i < drop_files.size(); ++i) {
        if (string_utils::tolower(drop_files[i].extension().string()) != ".pkg")
            continue;

        handled[i] = true;
        std::optional<size_t> license_index;
        for (size_t j = 0; j < drop_files.size(); ++j) {
            if (!handled[j] && is_license_file(drop_files[j])) {
                license_index = j;
                handled[j] = true;
                break;
            }
        }

        std::string zrif;
        if (license_index) {
            std::ifstream license_file(drop_files[*license_index], std::ios::binary | std::ios::ate);
            if (!license_file) {
                LOG_ERROR("Could not read dropped license file '{}'.", drop_files[*license_index]);
                continue;
            }
            zrif = rif2zrif(license_file);
            if (!validate_zrif(zrif)) {
                LOG_ERROR("Dropped license file '{}' is invalid.", drop_files[*license_index]);
                continue;
            }
        } else {
            zrif = find_pkg_zrif(drop_files[i], emuenv.vita_fs_path);
            if (zrif.empty()) {
                LOG_ERROR("No valid license was found for dropped package '{}'.", drop_files[i]);
                continue;
            }
        }

        if (install_pkg(drop_files[i], emuenv, zrif, [](float) {}, emuenv.cfg.auto_create_appmeta)) {
            LOG_INFO("Package '{}' installed successfully.", drop_files[i]);
            update_installed_app(emuenv, emuenv.app_info.app_title_id, emuenv.app_info.app_category);
        } else {
            LOG_ERROR("Failed to install dropped package '{}'.", drop_files[i]);
        }
    }

    for (size_t i = 0; i < drop_files.size(); ++i) {
        if (handled[i])
            continue;

        const auto &drop_file = drop_files[i];
        const auto extension = string_utils::tolower(drop_file.extension().string());
        if (extension == ".vpk" || extension == ".zip") {
            for (const auto &content : install_archive(emuenv, drop_file)) {
                if (content.state)
                    update_installed_app(emuenv, content.title_id, content.category);
            }
        } else if (is_license_file(drop_file)) {
            copy_license(emuenv, drop_file);
        } else if (fs::is_directory(drop_file)) {
            install_contents(emuenv, drop_file, [&](const std::string &title_id, const std::string &category) {
                update_installed_app(emuenv, title_id, category);
            });
        } else if (drop_file.filename() == "theme.xml") {
            install_contents(emuenv, drop_file.parent_path(), [&](const std::string &title_id, const std::string &category) {
                update_installed_app(emuenv, title_id, category);
            });
        } else {
            LOG_ERROR("File dropped: [{}] is not supported.", drop_file.filename());
        }
    }
}

void clear_keyboard_state(EmuEnvState &emuenv) {
    pressed_keys.clear();
    emuenv.ctrl.ps_alt_key_pressed.store(false, std::memory_order_relaxed);
    emuenv.ctrl.ps_alt_key_press_pending.store(false, std::memory_order_relaxed);
    const std::lock_guard<std::mutex> lock(emuenv.ctrl.mutex);
    emuenv.ctrl.keyboard_state = {};
    emuenv.ctrl.keyboard_press_latch = {};
    emuenv.ctrl.keyboard_press_latch_until = {};
}

void discard_pending_drop_files() {
    pending_drop_files.clear();
}

void toggle_pause(EmuEnvState &emuenv) {
    if (emuenv.renderer && emuenv.renderer->app_session_controller) {
        auto &session = emuenv.renderer->app_session_controller->get();
        if (session.is_running())
            session.set_pause_reason(app::AppSessionPauseReason::User, !session.is_paused());
    }
}

EventResult process_event(EmuEnvState &emuenv, const SDL_Event &event, bool allow_hotkeys) {
    EventResult result;
    switch (event.type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        result.outcome = EventOutcome::QuitRequested;
        break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        result.physical_key = physical_key_from_event(event.key);
        if (is_any_ime_active(emuenv)) {
            clear_keyboard_state(emuenv);
            break;
        }
        update_keyboard_state(emuenv, result.physical_key, event.type == SDL_EVENT_KEY_DOWN);
        if (event.type == SDL_EVENT_KEY_DOWN) {
            result.vita_button = button_from_physical_key(emuenv, result.physical_key);
            if (allow_hotkeys && !event.key.repeat && result.physical_key != input::PhysicalKeyCode::Unbound) {
#ifndef __ANDROID__
                if (event.key.scancode == input::physical_key_to_sdl_scancode(emuenv.cfg.keyboard_button_psbutton)
                    || event.key.scancode == input::physical_key_to_sdl_scancode(emuenv.cfg.keyboard_button_psbutton_alt))
                    toggle_pause(emuenv);
#endif
                if (result.physical_key == emuenv.cfg.keyboard_gui_toggle_touch
                    || result.physical_key == emuenv.cfg.keyboard_gui_toggle_touch_alt)
                    toggle_touchscreen(emuenv.touch);
                if (emuenv.renderer && emuenv.renderer->app_session_controller
                    && emuenv.renderer->app_session_controller->get().is_running()
                    && (result.physical_key == emuenv.cfg.keyboard_take_screenshot
                        || result.physical_key == emuenv.cfg.keyboard_take_screenshot_alt))
                    request_screenshot(emuenv);
                if (emuenv.window && (result.physical_key == emuenv.cfg.keyboard_gui_fullscreen || result.physical_key == emuenv.cfg.keyboard_gui_fullscreen_alt))
                    result.fullscreen_changed = set_fullscreen(emuenv, emuenv.window.get(),
                        !is_window_fullscreen(emuenv.window.get()));
                if (result.physical_key == emuenv.cfg.keyboard_gui_exit
                    || result.physical_key == emuenv.cfg.keyboard_gui_exit_alt)
                    result.outcome = EventOutcome::QuitRequested;
            }
        }
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        for (const auto &binding : get_controller_bindings_ext(emuenv)) {
            if (event.gbutton.button == binding.controller) {
                result.vita_button = binding.button;
                break;
            }
        }
        break;
    case SDL_EVENT_GAMEPAD_ADDED:
    case SDL_EVENT_GAMEPAD_REMOVED:
        refresh_controllers(emuenv.ctrl, emuenv);
        break;
    case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
    case SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION:
    case SDL_EVENT_GAMEPAD_TOUCHPAD_UP: {
        auto touchpad_event = event.gtouchpad;
        handle_touchpad_event(emuenv.touch, touchpad_event);
        break;
    }
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
        handle_motion_event(emuenv, event.gsensor.sensor, event.gsensor);
        break;
    case SDL_EVENT_SENSOR_UPDATE:
        handle_motion_event(emuenv, SDL_GetSensorTypeForID(event.sensor.which), event.sensor);
        break;
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED: {
        auto touch_event = event.tfinger;
        handle_touch_event(emuenv.touch, touch_event);
        break;
    }
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        clear_keyboard_state(emuenv);
        emuenv.touch.renderer_focused = false;
        emuenv.touch.mouse_button_left = false;
        emuenv.touch.mouse_button_right = false;
        emuenv.ctrl.overlay_mouse.pressed.store(false, std::memory_order_relaxed);
        break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
        emuenv.touch.renderer_focused = true;
        break;
    case SDL_EVENT_DROP_BEGIN:
        pending_drop_files.clear();
        break;
    case SDL_EVENT_DROP_FILE:
        if (event.drop.data)
            pending_drop_files.emplace_back(fs_utils::utf8_to_path(event.drop.data));
        break;
    case SDL_EVENT_DROP_COMPLETE: {
        std::vector<fs::path> other_drop_files;
        for (const auto &drop_file : pending_drop_files) {
            if (string_utils::tolower(drop_file.extension().string()) == ".pup")
                process_dropped_firmware(emuenv, drop_file, result);
            else
                other_drop_files.push_back(drop_file);
        }
        process_dropped_files(emuenv, other_drop_files);
        pending_drop_files.clear();
        break;
    }
    default:
        break;
    }

    return result;
}

bool set_fullscreen(EmuEnvState &emuenv, SDL_Window *window, bool fullscreen) {
    if (!window)
        return false;
    if (!SDL_SetWindowFullscreen(window, fullscreen)) {
        LOG_ERROR("Failed to set fullscreen mode: {}", SDL_GetError());
        return false;
    }

    if (emuenv.renderer)
        emuenv.renderer->set_fullscreen(fullscreen);
    return true;
}

} // namespace sdl

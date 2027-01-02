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

#pragma once

#include <cheat/cheat.h>

#include <QDialog>
#include <QPointer>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct EmuEnvState;
class GuiSettings;

class QCheckBox;
class QFormLayout;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QScrollArea;
class QThread;
class QTreeWidget;
class QTreeWidgetItem;

// Every game of the cheats folder, with what each cheat does and the values it lets the user pick.
// Cheats of the running game are toggled live, those of any other game only in memory until saved.
class CheatsDialog : public QDialog {
    Q_OBJECT

public:
    CheatsDialog(EmuEnvState &emuenv, std::shared_ptr<GuiSettings> gui_settings, QWidget *parent = nullptr);

    // Selects the game, listing it even when it has no cheat file yet. An empty id picks the running game.
    void set_app(const std::string &title_id, const QString &app_title);
    // `keep_changes` keeps the unsaved toggles and values of the games that are not running.
    void reload(bool keep_changes = true);
    // Reads the folder again and selects the last cheat of the game.
    void show_added_cheat(const std::string &title_id);

Q_SIGNALS:
    void search_requested();

private Q_SLOTS:
    void on_item_changed(QTreeWidgetItem *item, int column);
    void on_item_expanded(QTreeWidgetItem *item);
    void on_selection_changed();
    void on_reload();
    void on_master_toggled(bool enabled);
    void on_save();
    void on_open_file();
    void on_edit_cheat();
    void on_download_database();
    void on_tree_context_menu(const QPoint &pos);

private:
    struct Game {
        cheat::CheatGame info;
        QString title;
        // Of the installed game, empty when it is not.
        std::string app_version;
        bool installed = false;
        bool loaded = false;
        cheat::CheatFile file;
        QTreeWidgetItem *item = nullptr;
        // One for each cheat, either below the game or below the group of its version.
        std::vector<QTreeWidgetItem *> cheat_items;
    };

    bool is_live(const Game &game) const;
    std::string running_title_id() const;
    Game *selected_game();
    std::optional<size_t> selected_cheat() const;
    Game *find_game(const std::string &title_id);
    void load_game(Game &game);
    void populate_cheats(Game &game);
    void remember_groups();
    void select_game(const std::string &title_id, std::optional<size_t> cheat = std::nullopt);
    void set_cheat_enabled(Game &game, size_t index, bool enabled);
    void set_cheat_value(size_t game_index, size_t index, size_t value_index, uint32_t bits);
    void set_all_enabled(bool enabled);
    cheat::Compatibility compatibility(const Game &game, const cheat::Cheat &cheat) const;
    // What to tell the user about a cheat of another version, empty when there is nothing to say.
    QString mismatch_text(const Game &game, const cheat::Cheat &cheat) const;
    void apply_filter();
    void update_buttons();
    void update_status();
    void update_details();
    void update_codes();
    void add_info_row(const QString &label, const QString &text);
    void add_value_rows(const Game &game, size_t index);
    void install_database(const std::string &contents);

    EmuEnvState &emuenv;
    std::shared_ptr<GuiSettings> m_gui_settings;

    std::vector<Game> m_games;
    // Game the app list asked for, kept across reloads.
    std::string m_focus_title_id;
    QString m_focus_title;
    // Set while the tree is being filled, so that filling it does not toggle any cheat.
    bool m_populating = false;

    std::string m_last_running_title_id;
    // Whether the user left a group open, by title ID and name of the group.
    std::map<std::pair<std::string, QString>, bool> m_open_groups;

    QCheckBox *m_master = nullptr;
    QCheckBox *m_installed_only = nullptr;
    QLineEdit *m_filter = nullptr;
    QTreeWidget *m_tree = nullptr;
    QScrollArea *m_info_area = nullptr;
    QFormLayout *m_info = nullptr;
    QPlainTextEdit *m_codes = nullptr;
    QLabel *m_status = nullptr;
    QPushButton *m_enable_all_button = nullptr;
    QPushButton *m_disable_all_button = nullptr;
    QPushButton *m_save_button = nullptr;
    QPushButton *m_open_file_button = nullptr;
    QPushButton *m_download_button = nullptr;
    QPointer<QThread> m_download_thread;
};

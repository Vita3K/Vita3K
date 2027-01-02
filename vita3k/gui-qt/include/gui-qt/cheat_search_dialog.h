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

#include <cheat/search.h>

#include <QDialog>

#include <cstdint>
#include <optional>
#include <string>

struct EmuEnvState;

class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTableWidget;
class QTimer;

// Finds the address of a value in the memory of the running game, and makes a cheat of it.
class CheatSearchDialog : public QDialog {
    Q_OBJECT

public:
    explicit CheatSearchDialog(EmuEnvState &emuenv, QWidget *parent = nullptr);

    // Follows the running game, the results of another one are dropped.
    void update_state();

Q_SIGNALS:
    // The cheat file of the game has one more cheat, the last of its list.
    void cheat_added(const std::string &title_id);

private Q_SLOTS:
    void on_new_search();
    void on_filter_results();
    void on_result_selected();
    void on_apply_value();
    void on_add_cheat();
    void on_results_context_menu(const QPoint &pos);
    void refresh_result_values();

private:
    void show_results();
    cheat::SearchType picked_type() const;
    std::optional<uint32_t> selected_address() const;

    EmuEnvState &emuenv;

    cheat::MemorySearch m_search;
    std::string m_search_title_id;

    QLabel *m_search_hint = nullptr;
    QLineEdit *m_search_value = nullptr;
    QComboBox *m_search_type = nullptr;
    QPushButton *m_new_search_button = nullptr;
    QPushButton *m_filter_results_button = nullptr;
    QTableWidget *m_results = nullptr;
    QLabel *m_results_label = nullptr;
    QLineEdit *m_current_value = nullptr;
    QPushButton *m_apply_button = nullptr;
    QPushButton *m_add_cheat_button = nullptr;
    QTimer *m_refresh_timer = nullptr;
};

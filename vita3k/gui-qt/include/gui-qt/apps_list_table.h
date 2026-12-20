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

#include <app/state.h>
#include <compat/state.h>
#include <gui-qt/apps_list_columns.h>
#include <util/fs.h>

#include <QTableWidget>
#include <QThreadPool>

#include <atomic>
#include <optional>
#include <unordered_map>
#include <vector>

class EmuEnvState;

class AppsListTable : public QTableWidget {
    Q_OBJECT

public:
    explicit AppsListTable(QWidget *parent = nullptr);
    ~AppsListTable() override;

    // the sizes of the app folders are not calculated while a game is running
    void set_size_scan_paused(bool paused) { m_size_scan_paused = paused; }

    void populate(const std::vector<app::AppEntry> &apps,
        const std::map<std::string, app::AppTime> &user_times,
        const CompatState &compat,
        const fs::path &vita_fs_path,
        const fs::path &config_path);

    void adjust_icon_column();

    void resize_columns_to_contents(int spacing = 20);

    void restore_layout(const QByteArray &state);
    QByteArray save_layout() const;

    QStringList visible_column_keys() const;
    void restore_visible_columns(const QStringList &column_keys);

    void sort(int column, Qt::SortOrder order);
    int sort_column() const { return m_sort_column; }
    Qt::SortOrder sort_order() const { return m_sort_order; }

    void set_icon_size(QSize size);
    void repaint_icons();
    QSize icon_size() const { return m_icon_size; }
    void set_icon_crop(AppsListIconCrop crop);
    AppsListIconCrop icon_crop() const { return m_icon_crop; }
    const app::AppEntry *selected_app() const;
    std::vector<const app::AppEntry *> selected_apps() const;
    void set_search_text(const QString &text);

Q_SIGNALS:
    void app_boot_requested(const app::AppEntry &app);
    void app_selection_changed(const app::AppEntry *app);
    void context_menu_requested(const QPoint &global_pos, const std::vector<const app::AppEntry *> &apps);
    void list_refreshed();

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private Q_SLOTS:
    void on_column_header_clicked(int col);
    void show_header_context_menu(const QPoint &pos);

private:
    app::AppEntry app_from_row(int row) const;
    void setup_header();
    int visible_column_count() const;
    bool can_hide_column(int column) const;
    void set_column_hidden_with_guard(int column, bool hidden);
    void queue_sort_refresh();
    void apply_filters();
    QPixmap render_icon_pixmap(const QPixmap &source) const;
    QString compat_text(const CompatibilityState state) const;
    QColor compat_color(const CompatibilityState state) const;
    QPixmap compat_pixmap(const CompatibilityState state) const;

    QSize m_icon_size{ 75, 75 };
    AppsListIconCrop m_icon_crop{ AppsListIconCrop::Square };
    Qt::SortOrder m_sort_order{ Qt::AscendingOrder };
    int m_sort_column{ static_cast<int>(AppsListColumn::Title) };
    bool m_sort_refresh_queued{ false };
    QString m_search_text;
    std::optional<int> m_compat_filter;
    std::optional<int> m_parental_filter;
    std::unordered_map<std::string, quint64> m_size_cache;
    // walking every app folder must not compete with a running game
    std::atomic<bool> m_size_scan_paused{ false };
    std::atomic<bool> m_size_scan_cancelled{ false };
    QThreadPool m_size_pool;
};

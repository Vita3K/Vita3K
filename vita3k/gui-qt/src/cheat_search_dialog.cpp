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

#include <gui-qt/cheat_search_dialog.h>

#include <gui-qt/qt_utils.h>

#include <cheat/functions.h>
#include <emuenv/state.h>
#include <kernel/state.h>

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPushButton>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <climits>

namespace {

enum ResultColumn {
    RESULT_ADDRESS,
    RESULT_VALUE,
    RESULT_COUNT,
};

// Filling the table with millions of rows would freeze the dialog, the rest stays searchable.
constexpr int max_shown_results = 1000;

QString format_address(uint32_t address) {
    return QStringLiteral("0x") + QStringLiteral("%1").arg(address, 8, 16, QLatin1Char('0')).toUpper();
}

} // namespace

CheatSearchDialog::CheatSearchDialog(EmuEnvState &emuenv, QWidget *parent)
    : QDialog(parent)
    , emuenv(emuenv) {
    setWindowTitle(tr("Cheat Search"));
    setMinimumSize(520, 360);
    resize(720, 560);

    auto *layout = new QVBoxLayout(this);

    m_search_hint = new QLabel(this);
    m_search_hint->setWordWrap(true);
    layout->addWidget(m_search_hint);

    m_new_search_button = new QPushButton(tr("New Search"), this);
    m_new_search_button->setToolTip(tr("Look for the value in the whole memory of the running game."));
    m_filter_results_button = new QPushButton(tr("Filter Results"), this);
    m_filter_results_button->setToolTip(tr("Keep only the addresses that hold the value now. Change the value in game, then filter again."));
    m_search_value = new QLineEdit(this);
    m_search_value->setPlaceholderText(tr("Value, decimal or 0x hexadecimal"));
    m_search_type = new QComboBox(this);
    m_search_type->addItem(tr("Unsigned 8 bits"), static_cast<int>(cheat::SearchType::u8));
    m_search_type->addItem(tr("Signed 8 bits"), static_cast<int>(cheat::SearchType::s8));
    m_search_type->addItem(tr("Unsigned 16 bits"), static_cast<int>(cheat::SearchType::u16));
    m_search_type->addItem(tr("Signed 16 bits"), static_cast<int>(cheat::SearchType::s16));
    m_search_type->addItem(tr("Unsigned 32 bits"), static_cast<int>(cheat::SearchType::u32));
    m_search_type->addItem(tr("Signed 32 bits"), static_cast<int>(cheat::SearchType::s32));
    m_search_type->addItem(tr("Float 32 bits"), static_cast<int>(cheat::SearchType::f32));
    m_search_type->setCurrentIndex(m_search_type->findData(static_cast<int>(cheat::SearchType::s32)));

    auto *search_row = new QHBoxLayout;
    search_row->addWidget(m_new_search_button);
    search_row->addWidget(m_filter_results_button);
    search_row->addWidget(m_search_value, 1);
    search_row->addWidget(m_search_type);
    layout->addLayout(search_row);

    m_results = new QTableWidget(this);
    m_results->setColumnCount(RESULT_COUNT);
    m_results->setHorizontalHeaderLabels({ tr("Address"), tr("Current value") });
    m_results->verticalHeader()->setVisible(false);
    m_results->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_results->setSelectionMode(QAbstractItemView::SingleSelection);
    m_results->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_results->setContextMenuPolicy(Qt::CustomContextMenu);
    m_results->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_results->horizontalHeader()->setSectionResizeMode(RESULT_ADDRESS, QHeaderView::ResizeToContents);
    m_results->horizontalHeader()->setSectionResizeMode(RESULT_VALUE, QHeaderView::Stretch);
    m_results->setMinimumHeight(140);
    layout->addWidget(m_results, 1);

    m_results_label = new QLabel(this);
    m_results_label->setWordWrap(true);
    layout->addWidget(m_results_label);

    auto *value_row = new QHBoxLayout;
    value_row->addWidget(new QLabel(tr("Current value:"), this));
    m_current_value = new QLineEdit(this);
    m_current_value->setPlaceholderText(tr("Select a result"));
    value_row->addWidget(m_current_value, 1);
    m_apply_button = new QPushButton(tr("Apply"), this);
    m_apply_button->setToolTip(tr("Write this value to the selected address once."));
    value_row->addWidget(m_apply_button);
    m_add_cheat_button = new QPushButton(tr("Add as Cheat..."), this);
    m_add_cheat_button->setToolTip(tr("Add a cheat to the cheat file of the game that keeps the selected address at this value."));
    value_row->addWidget(m_add_cheat_button);
    layout->addLayout(value_row);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    layout->addWidget(buttons);

    // Otherwise Enter in a field also presses whichever button comes first.
    for (auto *button : findChildren<QPushButton *>())
        button->setAutoDefault(false);

    m_refresh_timer = new QTimer(this);
    m_refresh_timer->setInterval(500);

    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
    connect(m_new_search_button, &QPushButton::clicked, this, &CheatSearchDialog::on_new_search);
    connect(m_filter_results_button, &QPushButton::clicked, this, &CheatSearchDialog::on_filter_results);
    connect(m_search_value, &QLineEdit::returnPressed, this, [this] {
        if (m_search.has_searched())
            on_filter_results();
        else
            on_new_search();
    });
    // Results of one width mean nothing for another, so a new type starts over.
    connect(m_search_type, &QComboBox::currentIndexChanged, this, [this] {
        m_search.clear();
        show_results();
    });
    connect(m_results, &QTableWidget::itemSelectionChanged, this, &CheatSearchDialog::on_result_selected);
    connect(m_results, &QTableWidget::customContextMenuRequested, this, &CheatSearchDialog::on_results_context_menu);
    connect(m_results, &QTableWidget::cellDoubleClicked, this, [this] { on_add_cheat(); });
    connect(m_apply_button, &QPushButton::clicked, this, &CheatSearchDialog::on_apply_value);
    connect(m_current_value, &QLineEdit::returnPressed, this, &CheatSearchDialog::on_apply_value);
    connect(m_add_cheat_button, &QPushButton::clicked, this, &CheatSearchDialog::on_add_cheat);
    connect(m_refresh_timer, &QTimer::timeout, this, &CheatSearchDialog::refresh_result_values);

    update_state();
}

cheat::SearchType CheatSearchDialog::picked_type() const {
    return static_cast<cheat::SearchType>(m_search_type->currentData().toInt());
}

void CheatSearchDialog::update_state() {
    const std::string running = cheat::loaded_title_id(emuenv.cheat);
    if (running != m_search_title_id) {
        m_search.clear();
        m_search_title_id = running;
        m_current_value->clear();
    }

    const bool can_search = !running.empty();
    if (can_search) {
        const QString title = QString::fromStdString(emuenv.current_app_title);
        const QString name = title.isEmpty() ? QString::fromStdString(running) : title;
        m_search_hint->setText(tr("Search the memory of %1 for a value, change it in game, then filter the results until only its address is left.").arg(name));
    } else {
        m_search_hint->setText(tr("Start a game to search its memory."));
    }

    m_search_value->setEnabled(can_search);
    m_search_type->setEnabled(can_search);
    m_new_search_button->setEnabled(can_search);
    m_results->setEnabled(can_search);

    if (can_search)
        m_refresh_timer->start();
    else
        m_refresh_timer->stop();

    show_results();
}

void CheatSearchDialog::show_results() {
    const auto &results = m_search.results();
    const int shown = static_cast<int>(std::min<size_t>(results.size(), max_shown_results));

    m_results->clearContents();
    m_results->setRowCount(shown);
    for (int row = 0; row < shown; ++row) {
        m_results->setItem(row, RESULT_ADDRESS, new QTableWidgetItem(format_address(results[row])));
        m_results->setItem(row, RESULT_VALUE, new QTableWidgetItem());
    }
    refresh_result_values();

    if (!m_search.has_searched()) {
        m_results_label->clear();
    } else {
        QString text = tr("%n result(s)", "", static_cast<int>(std::min<size_t>(results.size(), INT_MAX)));
        if (static_cast<size_t>(shown) < results.size())
            text += QStringLiteral(" — ") + tr("showing the first %1, filter to narrow them down").arg(max_shown_results);
        if (m_search.truncated())
            text += QStringLiteral("\n") + tr("The search stopped after %1 matches, the addresses past them are missing. Search for a value that is rarer.").arg(cheat::MemorySearch::max_results);
        m_results_label->setText(text);
    }

    const bool running = !cheat::loaded_title_id(emuenv.cheat).empty();
    m_filter_results_button->setEnabled(running && m_search.has_searched());
    on_result_selected();
}

void CheatSearchDialog::refresh_result_values() {
    if (!isVisible() || cheat::loaded_title_id(emuenv.cheat).empty())
        return;

    const auto type = m_search.type();
    const auto &results = m_search.results();
    for (int row = 0; row < m_results->rowCount(); ++row) {
        auto *item = m_results->item(row, RESULT_VALUE);
        if (!item || (static_cast<size_t>(row) >= results.size()))
            continue;

        const auto value = cheat::read_search_value(emuenv.mem, results[row], type);
        const QString text = value ? QString::fromStdString(cheat::format_search_value(*value, type)) : tr("unreadable");
        if (item->text() != text)
            item->setText(text);
    }
}

std::optional<uint32_t> CheatSearchDialog::selected_address() const {
    const int row = m_results->currentRow();
    const auto &results = m_search.results();
    if ((row < 0) || (static_cast<size_t>(row) >= results.size()) || m_results->selectedItems().isEmpty())
        return std::nullopt;
    return results[row];
}

void CheatSearchDialog::on_result_selected() {
    const auto address = selected_address();
    const bool can_edit = address && !cheat::loaded_title_id(emuenv.cheat).empty();
    m_current_value->setEnabled(can_edit);
    m_apply_button->setEnabled(can_edit);
    m_add_cheat_button->setEnabled(can_edit);

    if (!can_edit) {
        m_current_value->clear();
        return;
    }

    const auto value = cheat::read_search_value(emuenv.mem, *address, m_search.type());
    m_current_value->setText(value ? QString::fromStdString(cheat::format_search_value(*value, m_search.type())) : QString());
}

void CheatSearchDialog::on_new_search() {
    if (cheat::loaded_title_id(emuenv.cheat).empty())
        return;

    const auto type = picked_type();
    const auto value = cheat::parse_search_value(m_search_value->text().toStdString(), type);
    if (!value) {
        m_results_label->setText(tr("\"%1\" is not a valid %2 value.").arg(m_search_value->text(), m_search_type->currentText()));
        return;
    }

    QApplication::setOverrideCursor(Qt::WaitCursor);
    m_search.new_search(emuenv.mem, type, *value);
    QApplication::restoreOverrideCursor();

    show_results();
}

void CheatSearchDialog::on_filter_results() {
    if (cheat::loaded_title_id(emuenv.cheat).empty() || !m_search.has_searched())
        return;

    const auto value = cheat::parse_search_value(m_search_value->text().toStdString(), m_search.type());
    if (!value) {
        m_results_label->setText(tr("\"%1\" is not a valid %2 value.").arg(m_search_value->text(), m_search_type->currentText()));
        return;
    }

    QApplication::setOverrideCursor(Qt::WaitCursor);
    m_search.filter(emuenv.mem, *value);
    QApplication::restoreOverrideCursor();

    show_results();
}

void CheatSearchDialog::on_apply_value() {
    const auto address = selected_address();
    if (!address)
        return;

    const auto value = cheat::parse_search_value(m_current_value->text().toStdString(), m_search.type());
    if (!value || !cheat::write_search_value(emuenv.mem, *address, m_search.type(), *value)) {
        m_results_label->setText(tr("Could not write \"%1\" to %2.").arg(m_current_value->text(), format_address(*address)));
        return;
    }

    refresh_result_values();
}

void CheatSearchDialog::on_add_cheat() {
    const auto address = selected_address();
    const std::string running = cheat::loaded_title_id(emuenv.cheat);
    if (!address || running.empty())
        return;

    const auto type = m_search.type();
    auto value = cheat::parse_search_value(m_current_value->text().toStdString(), type);
    if (!value)
        value = cheat::read_search_value(emuenv.mem, *address, type);
    if (!value)
        return;

    bool ok = false;
    const QString suggested = tr("%1 = %2").arg(format_address(*address), QString::fromStdString(cheat::format_search_value(*value, type)));
    const QString name = QInputDialog::getText(this, tr("Add Cheat"),
        tr("The cheat keeps %1 at %2. Name it:").arg(format_address(*address), QString::fromStdString(cheat::format_search_value(*value, type))),
        QLineEdit::Normal, suggested, &ok)
                             .simplified();
    if (!ok || name.isEmpty())
        return;

    cheat::Cheat added;
    added.name = name.toStdString();
    added.enabled = true;
    added.lines.push_back(cheat::make_write_code(*address, type, *value));

    if (!cheat::add_cheat(emuenv.cheat, emuenv.cheat_path, running, added, emuenv.mem,
            [this](uint32_t address, size_t size) { emuenv.kernel.invalidate_jit_cache(address, size); })) {
        gui::utils::show_message_box(this, QMessageBox::Warning, tr("Cheats"),
            tr("Failed to add the cheat to the cheat file of %1. Check the log for details.").arg(QString::fromStdString(running)),
            { { QStringLiteral("ok"), tr("OK"), QMessageBox::AcceptRole, true } });
        return;
    }

    emit cheat_added(running);
}

void CheatSearchDialog::on_results_context_menu(const QPoint &pos) {
    if (!m_results->itemAt(pos) || !selected_address())
        return;

    QMenu menu(this);
    menu.addAction(tr("Add as Cheat..."), this, &CheatSearchDialog::on_add_cheat);
    menu.addAction(tr("Copy Address"), this, [this] {
        if (const auto address = selected_address())
            QGuiApplication::clipboard()->setText(format_address(*address));
    });
    menu.exec(m_results->viewport()->mapToGlobal(pos));
}

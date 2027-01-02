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

#include <gui-qt/cheats_dialog.h>

#include <gui-qt/gui_settings.h>
#include <gui-qt/qt_utils.h>

#include <app/functions.h>
#include <cheat/functions.h>
#include <config/functions.h>
#include <config/state.h>
#include <emuenv/state.h>
#include <kernel/state.h>
#include <util/net_utils.h>
#include <util/string_utils.h>

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFontDatabase>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStyle>
#include <QThread>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <map>
#include <set>

namespace {

enum TreeColumn {
    COLUMN_NAME,
    COLUMN_VALUE,
    COLUMN_CODES,
    COLUMN_ON_BOOT,
    COLUMN_COUNT,
};

constexpr int game_role = Qt::UserRole;
constexpr int cheat_role = Qt::UserRole + 1;

QString format_nid(uint32_t nid) {
    return QStringLiteral("0x") + QStringLiteral("%1").arg(nid, 8, 16, QLatin1Char('0')).toUpper();
}

// Without the separator between thousands: several values are listed with commas between them.
QString format_number(double number, int precision) {
    QLocale locale;
    locale.setNumberOptions(QLocale::OmitGroupSeparator);
    return locale.toString(number, 'g', precision);
}

// The shortest number that stands for the same value: a float that was written as 0.1 is a bit more than that.
double shown_number(const cheat::CheatValue &value, uint32_t bits) {
    const double number = cheat::decode_value(value, bits);
    if (value.type != cheat::ValueType::float32)
        return number;

    for (int precision = 1; precision < 9; ++precision) {
        const double shorter = QString::number(number, 'g', precision).toDouble();
        if (static_cast<float>(shorter) == static_cast<float>(number))
            return shorter;
    }
    return QString::number(number, 'g', 9).toDouble();
}

QString format_value(const cheat::CheatValue &value, uint32_t bits) {
    return format_number(shown_number(value, bits), 10);
}

// Takes any float, but only shows the decimals it needs.
class FloatSpinBox : public QDoubleSpinBox {
public:
    FloatSpinBox() {
        // Enough to tell the smallest floats from each other.
        setDecimals(max_decimals);
    }

    QString textFromValue(double number) const override {
        QLocale locale = this->locale();
        locale.setNumberOptions(QLocale::OmitGroupSeparator);
        int decimals = 0;
        while ((decimals < max_decimals) && (static_cast<float>(QString::number(number, 'f', decimals).toDouble()) != static_cast<float>(number)))
            ++decimals;
        return locale.toString(number, 'f', decimals);
    }

private:
    static constexpr int max_decimals = 54;
};

QString values_text(const cheat::Cheat &cheat) {
    QStringList texts;
    for (const auto &value : cheat.values)
        texts.append(format_value(value, value.bits));
    return texts.join(QStringLiteral(", "));
}

bool is_mismatch(cheat::Compatibility compatibility) {
    return (compatibility == cheat::Compatibility::version_mismatch) || (compatibility == cheat::Compatibility::nid_mismatch);
}

} // namespace

CheatsDialog::CheatsDialog(EmuEnvState &emuenv, std::shared_ptr<GuiSettings> gui_settings, QWidget *parent)
    : QDialog(parent)
    , emuenv(emuenv)
    , m_gui_settings(std::move(gui_settings)) {
    setWindowTitle(tr("Cheat Manager"));
    setMinimumSize(640, 480);
    resize(900, 760);

    auto *layout = new QVBoxLayout(this);

    m_master = new QCheckBox(tr("Enable cheats"), this);
    m_master->setToolTip(tr("Master switch. When it is off, no cheat is applied to any game."));
    m_master->setChecked(emuenv.cfg.enable_cheats);

    m_installed_only = new QCheckBox(tr("Installed games only"), this);
    m_installed_only->setToolTip(tr("Hide the games of the cheat databases that are not in the app list."));
    m_installed_only->setChecked(m_gui_settings && m_gui_settings->get_value(gui::ch_installedOnly).toBool());

    auto *top_layout = new QHBoxLayout;
    top_layout->addWidget(m_master);
    top_layout->addSpacing(16);
    top_layout->addWidget(m_installed_only);
    top_layout->addStretch();
    layout->addLayout(top_layout);

    m_enable_all_button = new QPushButton(tr("Enable All"), this);
    m_enable_all_button->setToolTip(tr("Turn on the cheats of the selected game, except for those written for another version."));
    m_disable_all_button = new QPushButton(tr("Disable All"), this);
    m_disable_all_button->setToolTip(tr("Turn off every cheat of the selected game."));

    auto *filter_layout = new QHBoxLayout;
    filter_layout->addWidget(new QLabel(tr("Search:"), this));
    m_filter = new QLineEdit(this);
    m_filter->setPlaceholderText(tr("Filter by game, title ID or cheat name"));
    m_filter->setClearButtonEnabled(true);
    filter_layout->addWidget(m_filter);
    filter_layout->addWidget(m_enable_all_button);
    filter_layout->addWidget(m_disable_all_button);
    layout->addLayout(filter_layout);

    m_tree = new QTreeWidget(this);
    m_tree->setColumnCount(COLUMN_COUNT);
    m_tree->setHeaderLabels({ tr("Game / Cheat"), tr("Value"), tr("Codes"), tr("On boot") });
    m_tree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_tree->setUniformRowHeights(true);
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    m_tree->header()->setStretchLastSection(false);
    m_tree->header()->setSectionResizeMode(COLUMN_NAME, QHeaderView::Stretch);
    m_tree->header()->setSectionResizeMode(COLUMN_VALUE, QHeaderView::ResizeToContents);
    m_tree->header()->setSectionResizeMode(COLUMN_CODES, QHeaderView::ResizeToContents);
    m_tree->header()->setSectionResizeMode(COLUMN_ON_BOOT, QHeaderView::ResizeToContents);

    m_info_area = new QScrollArea(this);
    m_info_area->setWidgetResizable(true);

    m_codes = new QPlainTextEdit(this);
    m_codes->setReadOnly(true);
    m_codes->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_codes->setLineWrapMode(QPlainTextEdit::NoWrap);
    m_codes->setPlaceholderText(tr("Select a cheat to see its codes"));

    auto *details_splitter = new QSplitter(Qt::Horizontal, this);
    details_splitter->addWidget(m_info_area);
    details_splitter->addWidget(m_codes);
    details_splitter->setStretchFactor(0, 3);
    details_splitter->setStretchFactor(1, 2);
    details_splitter->setSizes({ 540, 340 });

    auto *splitter = new QSplitter(Qt::Vertical, this);
    splitter->addWidget(m_tree);
    splitter->addWidget(details_splitter);
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 2);
    splitter->setSizes({ 360, 240 });
    layout->addWidget(splitter, 1);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    layout->addWidget(m_status);

    auto *button_layout = new QHBoxLayout;
    auto *reload_button = new QPushButton(tr("Reload"), this);
    reload_button->setToolTip(tr("Read the cheats folder again, for instance after editing a cheat file."));
    m_save_button = new QPushButton(tr("Save"), this);
    m_save_button->setToolTip(tr("Write the cheats of the selected game that are on and their values back to its cheat file, so that they are the same next time it boots."));
    m_open_file_button = new QPushButton(tr("Open Cheat File"), this);
    m_open_file_button->setToolTip(tr("Open the cheat file of the selected game in the default editor."));
    auto *open_folder_button = new QPushButton(tr("Open Cheats Folder"), this);
    button_layout->addWidget(reload_button);
    button_layout->addWidget(m_save_button);
    button_layout->addWidget(m_open_file_button);
    m_download_button = new QPushButton(tr("Download cheat.db"), this);
    m_download_button->setToolTip(tr("Get the latest cheats for every game from vita3k-patches. A cheat file named after a game still comes first."));
    button_layout->addWidget(open_folder_button);
    button_layout->addWidget(m_download_button);
    button_layout->addStretch();
    auto *search_button = new QPushButton(tr("Cheat Search..."), this);
    search_button->setToolTip(tr("Look for a value in the memory of the running game and make a cheat of it."));
    button_layout->addWidget(search_button);
    layout->addLayout(button_layout);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    layout->addWidget(buttons);

    // Otherwise Enter in a field also presses whichever button comes first.
    for (auto *button : findChildren<QPushButton *>())
        button->setAutoDefault(false);

    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
    connect(m_master, &QCheckBox::toggled, this, &CheatsDialog::on_master_toggled);
    connect(m_filter, &QLineEdit::textChanged, this, [this] { apply_filter(); });
    connect(m_installed_only, &QCheckBox::toggled, this, [this](bool checked) {
        if (m_gui_settings)
            m_gui_settings->set_value(gui::ch_installedOnly, checked);
        apply_filter();
        update_status();
    });
    connect(m_tree, &QTreeWidget::itemChanged, this, &CheatsDialog::on_item_changed);
    connect(m_tree, &QTreeWidget::itemExpanded, this, &CheatsDialog::on_item_expanded);
    connect(m_tree, &QTreeWidget::itemSelectionChanged, this, &CheatsDialog::on_selection_changed);
    connect(m_enable_all_button, &QPushButton::clicked, this, [this] { set_all_enabled(true); });
    connect(m_disable_all_button, &QPushButton::clicked, this, [this] { set_all_enabled(false); });
    connect(reload_button, &QPushButton::clicked, this, &CheatsDialog::on_reload);
    connect(m_save_button, &QPushButton::clicked, this, &CheatsDialog::on_save);
    connect(m_open_file_button, &QPushButton::clicked, this, &CheatsDialog::on_open_file);
    connect(open_folder_button, &QPushButton::clicked, this, [this] { gui::utils::open_dir(this->emuenv.cheat_path); });
    connect(m_download_button, &QPushButton::clicked, this, &CheatsDialog::on_download_database);
    connect(search_button, &QPushButton::clicked, this, &CheatsDialog::search_requested);
    connect(m_tree, &QTreeWidget::customContextMenuRequested, this, &CheatsDialog::on_tree_context_menu);

    reload();
}

std::string CheatsDialog::running_title_id() const {
    return cheat::loaded_title_id(emuenv.cheat);
}

// io.title_id is also set by the live area of a game that is not running.
bool CheatsDialog::is_live(const Game &game) const {
    return game.info.title_id == running_title_id();
}

CheatsDialog::Game *CheatsDialog::find_game(const std::string &title_id) {
    const auto it = std::ranges::find_if(m_games, [&](const Game &game) { return game.info.title_id == title_id; });
    return (it == m_games.end()) ? nullptr : &*it;
}

CheatsDialog::Game *CheatsDialog::selected_game() {
    const auto *item = m_tree->currentItem();
    if (!item)
        return nullptr;

    const auto index = item->data(COLUMN_NAME, game_role).toULongLong();
    return (index < m_games.size()) ? &m_games[index] : nullptr;
}

std::optional<size_t> CheatsDialog::selected_cheat() const {
    const auto *item = m_tree->currentItem();
    if (!item || !item->data(COLUMN_NAME, cheat_role).isValid())
        return std::nullopt;
    return static_cast<size_t>(item->data(COLUMN_NAME, cheat_role).toULongLong());
}

void CheatsDialog::set_app(const std::string &title_id, const QString &app_title) {
    m_focus_title_id = string_utils::toupper(title_id);
    m_focus_title = app_title;
    reload();

    const std::string target = m_focus_title_id.empty() ? running_title_id() : m_focus_title_id;
    if (Game *game = find_game(target)) {
        game->item->setExpanded(true);
        select_game(target);
    }
}

void CheatsDialog::on_reload() {
    // Re-reading lets the file be edited without a restart, at the cost of dropping toggles.
    const auto running = running_title_id();
    if (!running.empty()) {
        cheat::reload(emuenv.cheat, emuenv.cheat_path, running, emuenv.mem,
            [this](uint32_t address, size_t size) { emuenv.kernel.invalidate_jit_cache(address, size); });
    }

    reload(false);
}

void CheatsDialog::reload(bool keep_changes) {
    std::string selected_title_id;
    std::optional<size_t> selected_index;
    if (const Game *game = selected_game()) {
        selected_title_id = game->info.title_id;
        selected_index = selected_cheat();
    }

    remember_groups();
    std::set<std::string> expanded;
    for (const auto &game : m_games) {
        if (game.item && game.item->isExpanded())
            expanded.insert(game.info.title_id);
    }

    // Changes to a game that is not running only exist here until saved, a game starting or another one being saved must not drop them.
    std::map<std::string, std::vector<cheat::Cheat>> unsaved;
    if (keep_changes) {
        for (auto &game : m_games) {
            const auto changed = [](const cheat::Cheat &cheat) {
                return (cheat.enabled != cheat.enabled_on_boot)
                    || std::ranges::any_of(cheat.values, [](const cheat::CheatValue &value) { return value.bits != value.saved_bits; });
            };
            if (game.loaded && !is_live(game) && std::ranges::any_of(game.file.cheats, changed))
                unsaved.emplace(game.info.title_id, std::move(game.file.cheats));
        }
    }

    std::map<std::string, std::pair<QString, std::string>> apps;
    for (const auto &app : app::get_apps(emuenv))
        apps.emplace(app.title_id, std::pair{ QString::fromStdString(app.title), app.app_ver });

    const std::string running = running_title_id();

    m_games.clear();
    for (auto &info : cheat::list_cheat_games(emuenv.cheat_path))
        m_games.push_back(Game{ .info = std::move(info) });

    // A game without any cheat file is still listed when it runs or the app list asked for it, the search adds to it.
    for (const auto &title_id : { running, m_focus_title_id }) {
        if (!title_id.empty() && !find_game(title_id))
            m_games.push_back(Game{ .info = { .title_id = title_id } });
    }

    for (auto &game : m_games) {
        const auto &title_id = game.info.title_id;
        if (const auto it = apps.find(title_id); it != apps.end()) {
            game.installed = true;
            game.title = it->second.first;
            game.app_version = it->second.second;
        } else if (title_id == running) {
            game.title = QString::fromStdString(emuenv.current_app_title);
        } else if (title_id == m_focus_title_id) {
            game.title = m_focus_title;
        }
        if (game.title.isEmpty())
            game.title = QString::fromStdString(game.info.name);
    }

    std::ranges::sort(m_games, [&](const Game &a, const Game &b) {
        const bool a_running = a.info.title_id == running;
        const bool b_running = b.info.title_id == running;
        if (a_running != b_running)
            return a_running;
        const QString &a_title = a.title.isEmpty() ? QString::fromStdString(a.info.title_id) : a.title;
        const QString &b_title = b.title.isEmpty() ? QString::fromStdString(b.info.title_id) : b.title;
        return a_title.compare(b_title, Qt::CaseInsensitive) < 0;
    });

    m_populating = true;
    m_tree->clear();
    for (size_t i = 0; i < m_games.size(); ++i) {
        Game &game = m_games[i];
        const QString title_id = QString::fromStdString(game.info.title_id);

        auto *item = new QTreeWidgetItem(m_tree);
        item->setText(COLUMN_NAME, game.title.isEmpty() ? title_id : tr("%1 (%2)").arg(game.title, title_id));
        item->setData(COLUMN_NAME, game_role, static_cast<qulonglong>(i));
        item->setChildIndicatorPolicy(QTreeWidgetItem::ShowIndicator);
        if (is_live(game)) {
            auto font = item->font(COLUMN_NAME);
            font.setBold(true);
            item->setFont(COLUMN_NAME, font);
            item->setToolTip(COLUMN_NAME, tr("Running, its cheats are turned on and off right away."));
        }
        game.item = item;

        if (is_live(game) || expanded.contains(game.info.title_id)) {
            load_game(game);
            item->setExpanded(true);
        }

        if (const auto it = unsaved.find(game.info.title_id); (it != unsaved.end()) && !is_live(game)) {
            load_game(game);
            cheat::keep_unsaved_changes(it->second, game.file.cheats);
            populate_cheats(game);
        }
    }
    m_populating = false;

    // Opened from the Manage menu, the dialog follows whichever game starts.
    const bool running_changed = running != m_last_running_title_id;
    m_last_running_title_id = running;
    if (running_changed && !running.empty() && m_focus_title_id.empty())
        select_game(running);
    else if (!selected_title_id.empty())
        select_game(selected_title_id, selected_index);
    else if (!running.empty())
        select_game(running);

    apply_filter();
    on_selection_changed();
}

void CheatsDialog::load_game(Game &game) {
    if (game.loaded)
        return;

    if (is_live(game)) {
        game.file = cheat::snapshot(emuenv.cheat);
    } else if (!game.info.path.empty()) {
        game.file = cheat::parse_cheat_file(game.info.path, game.info.title_id);
        for (auto &cheat : game.file.cheats)
            cheat.enabled = cheat.enabled_on_boot;
    }
    game.loaded = true;

    populate_cheats(game);
}

void CheatsDialog::remember_groups() {
    for (const auto &game : m_games) {
        for (int i = 0; game.item && (i < game.item->childCount()); ++i) {
            const auto *group = game.item->child(i);
            if (!group->data(COLUMN_NAME, cheat_role).isValid())
                m_open_groups[{ game.info.title_id, group->text(COLUMN_NAME) }] = group->isExpanded();
        }
    }
}

void CheatsDialog::populate_cheats(Game &game) {
    const bool was_populating = m_populating;
    m_populating = true;

    auto *item = game.item;
    qDeleteAll(item->takeChildren());
    game.cheat_items.clear();

    const auto game_index = item->data(COLUMN_NAME, game_role);

    // A file may hold the cheats of several versions, those for this game come first and the ones for another last.
    struct Group {
        cheat::Compatibility compatibility;
        QString name;
        QString warning;
        QTreeWidgetItem *item = nullptr;
        int count = 0;
    };
    std::vector<Group> groups;
    std::vector<size_t> group_of_cheat;
    for (const auto &cheat : game.file.cheats) {
        Group group{ .compatibility = compatibility(game, cheat), .warning = mismatch_text(game, cheat) };
        group.name = cheat.info.version.empty() ? tr("Unknown version") : tr("Version %1").arg(QString::fromStdString(cheat.info.version));
        if (group.compatibility == cheat::Compatibility::nid_mismatch)
            group.name = tr("%1, NID %2").arg(group.name, format_nid(*cheat.info.nid));
        // Cheats of the same version by several authors, of which only some gave a NID, stay together.
        const auto it = std::ranges::find_if(groups, [&](const Group &other) {
            return (other.name == group.name) && (is_mismatch(other.compatibility) == is_mismatch(group.compatibility));
        });
        group_of_cheat.push_back(static_cast<size_t>(it - groups.begin()));
        if (it == groups.end())
            groups.push_back(std::move(group));
        ++groups[group_of_cheat.back()].count;
    }

    if (groups.size() > 1) {
        std::vector<Group *> order;
        for (auto &group : groups)
            order.push_back(&group);
        std::ranges::stable_sort(order, {}, [](const Group *group) {
            return is_mismatch(group->compatibility) ? 2 : ((group->compatibility == cheat::Compatibility::match) ? 0 : 1);
        });
        for (auto *group : order) {
            const bool mismatch = is_mismatch(group->compatibility);
            group->item = new QTreeWidgetItem(item);
            group->item->setText(COLUMN_NAME, group->name);
            group->item->setText(COLUMN_CODES, tr("%n cheat(s)", "", group->count));
            group->item->setData(COLUMN_NAME, game_role, game_index);
            if (mismatch) {
                group->item->setIcon(COLUMN_NAME, style()->standardIcon(QStyle::SP_MessageBoxWarning));
                group->item->setToolTip(COLUMN_NAME, group->warning);
            }
        }
    }

    for (size_t i = 0; i < game.file.cheats.size(); ++i) {
        const auto &cheat = game.file.cheats[i];

        auto *group_item = groups[group_of_cheat[i]].item;
        auto *child = new QTreeWidgetItem(group_item ? group_item : item);
        game.cheat_items.push_back(child);
        child->setText(COLUMN_NAME, QString::fromStdString(cheat.name));
        child->setData(COLUMN_NAME, game_role, game_index);
        child->setData(COLUMN_NAME, cheat_role, static_cast<qulonglong>(i));
        child->setFlags(child->flags() | Qt::ItemIsUserCheckable);
        child->setCheckState(COLUMN_NAME, cheat.enabled ? Qt::Checked : Qt::Unchecked);
        child->setText(COLUMN_VALUE, values_text(cheat));
        child->setText(COLUMN_CODES, QString::number(cheat.lines.size()));
        child->setText(COLUMN_ON_BOOT, cheat.enabled_on_boot ? tr("Yes") : tr("No"));
        if (cheat.broken) {
            child->setForeground(COLUMN_NAME, palette().brush(QPalette::Disabled, QPalette::Text));
            child->setToolTip(COLUMN_NAME, tr("Vita3K could not interpret these codes, so the cheat is not applied."));
        } else if (const QString warning = mismatch_text(game, cheat); !warning.isEmpty()) {
            child->setIcon(COLUMN_NAME, style()->standardIcon(QStyle::SP_MessageBoxWarning));
            child->setToolTip(COLUMN_NAME, warning);
        }
    }

    for (const auto &group : groups) {
        if (!group.item)
            continue;
        const auto open = m_open_groups.find({ game.info.title_id, group.name });
        group.item->setExpanded((open != m_open_groups.end()) ? open->second : !is_mismatch(group.compatibility));
    }

    item->setText(COLUMN_CODES, game.file.cheats.empty() ? QString() : tr("%n cheat(s)", "", static_cast<int>(game.file.cheats.size())));
    if (game.file.cheats.empty())
        item->setChildIndicatorPolicy(QTreeWidgetItem::DontShowIndicatorWhenChildless);

    m_populating = was_populating;
}

void CheatsDialog::select_game(const std::string &title_id, std::optional<size_t> cheat) {
    Game *game = find_game(title_id);
    if (!game || !game->item)
        return;

    QTreeWidgetItem *target = game->item;
    if (cheat && (*cheat < game->cheat_items.size())) {
        target = game->cheat_items[*cheat];
        for (auto *parent = target->parent(); parent; parent = parent->parent())
            parent->setExpanded(true);
    }

    m_tree->setCurrentItem(target);
    m_tree->scrollToItem(target);
}

void CheatsDialog::on_item_expanded(QTreeWidgetItem *item) {
    if (!item || item->parent())
        return;

    const auto index = item->data(COLUMN_NAME, game_role).toULongLong();
    if (index >= m_games.size() || m_games[index].loaded)
        return;

    load_game(m_games[index]);
    apply_filter();
    update_buttons();
    update_status();
}

void CheatsDialog::on_selection_changed() {
    update_buttons();
    update_status();
    update_details();
}

void CheatsDialog::apply_filter() {
    const QString needle = m_filter->text().trimmed();
    const bool installed_only = m_installed_only->isChecked();
    for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
        auto *game_item = m_tree->topLevelItem(i);
        const auto index = game_item->data(COLUMN_NAME, game_role).toULongLong();
        if (installed_only && (index < m_games.size()) && !m_games[index].installed && !is_live(m_games[index])) {
            game_item->setHidden(true);
            continue;
        }

        const bool game_matches = needle.isEmpty() || game_item->text(COLUMN_NAME).contains(needle, Qt::CaseInsensitive);

        bool any_cheat_matches = false;
        std::set<QTreeWidgetItem *> matching_groups;
        if (index < m_games.size()) {
            for (auto *cheat_item : m_games[index].cheat_items) {
                const bool matches = cheat_item->text(COLUMN_NAME).contains(needle, Qt::CaseInsensitive);
                cheat_item->setHidden(!game_matches && !matches);
                if (!needle.isEmpty() && matches) {
                    any_cheat_matches = true;
                    matching_groups.insert(cheat_item->parent());
                }
            }
        }
        for (int c = 0; c < game_item->childCount(); ++c) {
            auto *group = game_item->child(c);
            if (group->data(COLUMN_NAME, cheat_role).isValid())
                continue;
            group->setHidden(!game_matches && !matching_groups.contains(group));
            if (!game_matches && matching_groups.contains(group))
                group->setExpanded(true);
        }

        game_item->setHidden(!game_matches && !any_cheat_matches);
        if (any_cheat_matches && !game_matches)
            game_item->setExpanded(true);
    }

    // Enable All, Disable All and Save act on the current game, which must not be one the filter hides.
    bool current_hidden = false;
    for (const auto *item = m_tree->currentItem(); item; item = item->parent())
        current_hidden |= item->isHidden();
    if (current_hidden) {
        m_tree->clearSelection();
        m_tree->setCurrentItem(nullptr);
        on_selection_changed();
    }
}

void CheatsDialog::update_buttons() {
    const Game *game = selected_game();
    const bool has_cheats = game && game->loaded && !game->file.cheats.empty();
    m_enable_all_button->setEnabled(has_cheats);
    m_disable_all_button->setEnabled(has_cheats);
    m_save_button->setEnabled(has_cheats);
    // A file that parsed to nothing still opens, that is how the user finds out what is wrong.
    m_open_file_button->setEnabled(game && !game->info.path.empty());
}

void CheatsDialog::update_status() {
    const Game *game = selected_game();
    if (!game) {
        const auto installed = std::ranges::count_if(m_games, [](const Game &game) { return game.installed; });
        if (m_games.empty()) {
            m_status->setText(tr("No cheat file in %1. Put FinalCheat / VitaCheat databases there, named after the title ID of the game (e.g. PCSA00147.psv).")
                    .arg(gui::utils::to_qt_path(emuenv.cheat_path)));
        } else {
            m_status->setText(tr("%n game(s) with cheats, %1 of them installed.", "", static_cast<int>(m_games.size())).arg(installed));
        }
        return;
    }

    if (!game->loaded) {
        m_status->clear();
        return;
    }

    const auto enabled = std::ranges::count_if(game->file.cheats, [](const cheat::Cheat &cheat) { return cheat.enabled; });
    QString status = tr("%n cheat(s) on out of %1", "", static_cast<int>(enabled)).arg(game->file.cheats.size());
    if (!game->file.cheats.empty() && !is_live(*game))
        status += QStringLiteral(" — ") + tr("this game is not running, press Save to have these cheats on when it boots");

    const auto mismatched = std::ranges::count_if(game->file.cheats, [&](const cheat::Cheat &cheat) { return cheat.enabled && is_mismatch(compatibility(*game, cheat)); });
    if (mismatched > 0)
        status += QStringLiteral("\n") + tr("%n of them written for another version of the game, they may do nothing or crash it", "", static_cast<int>(mismatched));

    m_status->setText(status);
}

cheat::Compatibility CheatsDialog::compatibility(const Game &game, const cheat::Cheat &cheat) const {
    // Only the running game has its executable loaded, the version of the others comes from the app list.
    if (is_live(game)) {
        const auto [version, nid] = cheat::loaded_executable(emuenv.cheat);
        return cheat::check_compatibility(cheat.info, version, nid);
    }
    return cheat::check_compatibility(cheat.info, game.app_version, std::nullopt);
}

QString CheatsDialog::mismatch_text(const Game &game, const cheat::Cheat &cheat) const {
    switch (compatibility(game, cheat)) {
    case cheat::Compatibility::nid_mismatch:
        return tr("Written for the executable with the NID %1, this game has %2. The cheat may do nothing or crash the game.")
            .arg(format_nid(*cheat.info.nid), format_nid(*cheat::loaded_executable(emuenv.cheat).second));
    case cheat::Compatibility::version_mismatch:
        return tr("Written for version %1, this game is version %2. The cheat may do nothing or crash the game.")
            .arg(QString::fromStdString(cheat.info.version), QString::fromStdString(is_live(game) ? cheat::loaded_executable(emuenv.cheat).first : game.app_version));
    default:
        return {};
    }
}

void CheatsDialog::add_info_row(const QString &label, const QString &text) {
    if (text.isEmpty())
        return;

    auto *value = new QLabel(text);
    // Everything here comes from a file somebody else wrote.
    value->setTextFormat(Qt::PlainText);
    value->setWordWrap(true);
    value->setTextInteractionFlags(Qt::TextSelectableByMouse);
    if (label.isEmpty())
        m_info->addRow(value);
    else
        m_info->addRow(label, value);
}

void CheatsDialog::add_value_rows(const Game &game, size_t index) {
    const auto &cheat = game.file.cheats[index];
    const auto game_index = static_cast<size_t>(&game - m_games.data());
    for (size_t i = 0; i < cheat.values.size(); ++i) {
        const auto &value = cheat.values[i];
        const double current = shown_number(value, value.bits);
        const bool is_float = value.type == cheat::ValueType::float32;

        // 32-bit integers do not fit a QSpinBox, all of them do fit a double.
        auto *spin_box = is_float ? new FloatSpinBox : new QDoubleSpinBox;
        if (!is_float)
            spin_box->setDecimals(0);
        spin_box->setSingleStep(is_float ? 0.1 : 1);
        // A file edited by hand may hold a value outside of the range, showing another one would be a lie.
        spin_box->setRange(std::min(value.minimum, current), std::max(value.maximum, current));
        spin_box->setValue(current);
        spin_box->setMinimumWidth(120);

        auto *reset_button = new QPushButton(tr("Default"));
        reset_button->setAutoDefault(false);
        reset_button->setToolTip(tr("Go back to %1.").arg(format_value(value, value.default_bits)));
        reset_button->setEnabled(value.bits != value.default_bits);

        auto *range = new QLabel(tr("%1 to %2").arg(format_number(value.minimum, 10), format_number(value.maximum, 10)));
        range->setEnabled(false);

        auto *row = new QHBoxLayout;
        row->addWidget(spin_box);
        row->addWidget(reset_button);
        row->addWidget(range);
        row->addStretch();
        auto *label = new QLabel(tr("%1:").arg(QString::fromStdString(value.name)));
        label->setTextFormat(Qt::PlainText);
        m_info->addRow(label, row);

        const auto apply = [this, game_index, index, i, spin_box, reset_button, value](uint32_t bits) {
            set_cheat_value(game_index, index, i, bits);
            reset_button->setEnabled(bits != value.default_bits);
            // What is applied is not what was typed when that is out of the range, or has more digits than a float.
            if (const double number = shown_number(value, bits); spin_box->value() != number) {
                const QSignalBlocker blocker(spin_box);
                spin_box->setValue(number);
            }
        };
        connect(spin_box, &QDoubleSpinBox::valueChanged, this, [apply, value](double number) { apply(cheat::encode_value(value, number)); });
        connect(reset_button, &QPushButton::clicked, this, [apply, value] { apply(value.default_bits); });
    }
}

void CheatsDialog::update_details() {
    // Replaces the widget of the previous selection along with every row in it.
    auto *content = new QWidget;
    m_info = new QFormLayout(content);
    m_info->setRowWrapPolicy(QFormLayout::WrapLongRows);

    const Game *game = selected_game();
    const auto index = selected_cheat();
    if (!game) {
        add_info_row({}, tr("Select a game or a cheat."));
    } else if (!index || !game->loaded || (*index >= game->file.cheats.size())) {
        const QString title_id = QString::fromStdString(game->info.title_id);
        add_info_row(tr("Game:"), game->title);
        add_info_row(tr("Title ID:"), title_id);
        add_info_row(tr("Version:"), QString::fromStdString(game->app_version));
        if (is_live(*game)) {
            if (const auto nid = cheat::loaded_executable(emuenv.cheat).second)
                add_info_row(tr("NID:"), format_nid(*nid));
        }
        if (game->info.path.empty()) {
            add_info_row({}, tr("No cheat file yet. Add a cheat with Cheat Search while the game runs, or put %1.psv in %2.").arg(title_id, gui::utils::to_qt_path(emuenv.cheat_path)));
        } else {
            add_info_row(tr("File:"), gui::utils::to_qt_path(game->info.path.filename()));
        }
    } else {
        const auto &cheat = game->file.cheats[*index];

        auto *name = new QLabel(QString::fromStdString(cheat.name));
        name->setTextFormat(Qt::PlainText);
        name->setWordWrap(true);
        auto font = name->font();
        font.setBold(true);
        name->setFont(font);
        m_info->addRow(name);

        if (cheat.broken)
            add_info_row({}, tr("Vita3K could not interpret these codes, so the cheat is not applied. See the log for details."));
        if (const QString warning = mismatch_text(*game, cheat); !warning.isEmpty())
            add_info_row({}, QStringLiteral("\u26A0 ") + warning);

        add_value_rows(*game, *index);

        add_info_row({}, QString::fromStdString(cheat.description));
        const bool matches = compatibility(*game, cheat) == cheat::Compatibility::match;
        add_info_row(tr("Version:"), (matches && !cheat.info.version.empty()) ? tr("%1 (matches this game)").arg(QString::fromStdString(cheat.info.version)) : QString::fromStdString(cheat.info.version));
        add_info_row(tr("NID:"), cheat.info.nid ? format_nid(*cheat.info.nid) : QString());
        add_info_row(tr("Region:"), QString::fromStdString(cheat.info.region));
        add_info_row(tr("Author:"), QString::fromStdString(cheat.info.author));
        add_info_row(tr("Notes:"), QString::fromStdString(cheat.info.notes));
        add_info_row(tr("File:"), tr("%1, line %2").arg(gui::utils::to_qt_path(game->file.path.filename())).arg(cheat.line_number));
    }

    m_info_area->setWidget(content);
    update_codes();
}

void CheatsDialog::update_codes() {
    const Game *game = selected_game();
    const auto index = selected_cheat();
    if (!game || !index || !game->loaded || (*index >= game->file.cheats.size())) {
        m_codes->clear();
        return;
    }

    QString text;
    for (const auto &line : game->file.cheats[*index].lines)
        text += QString::fromStdString(cheat::format_code_line(line)) + QStringLiteral("\n");
    m_codes->setPlainText(text);
}

void CheatsDialog::set_cheat_value(size_t game_index, size_t index, size_t value_index, uint32_t bits) {
    if ((game_index >= m_games.size()) || (index >= m_games[game_index].file.cheats.size()))
        return;

    Game &game = m_games[game_index];
    auto &cheat = game.file.cheats[index];
    cheat::set_value_bits(cheat, value_index, bits);
    if (is_live(game))
        cheat::set_cheat_value(emuenv.cheat, index, value_index, bits);

    if (index < game.cheat_items.size()) {
        const QSignalBlocker blocker(m_tree);
        game.cheat_items[index]->setText(COLUMN_VALUE, values_text(cheat));
    }
    update_codes();
}

void CheatsDialog::set_cheat_enabled(Game &game, size_t index, bool enabled) {
    if (index >= game.file.cheats.size())
        return;

    game.file.cheats[index].enabled = enabled;

    if (!is_live(game))
        return;

    cheat::set_cheat_enabled(emuenv.cheat, index, enabled, emuenv.mem,
        [this](uint32_t address, size_t size) { emuenv.kernel.invalidate_jit_cache(address, size); });
}

void CheatsDialog::set_all_enabled(bool enabled) {
    Game *game = selected_game();
    if (!game || !game->loaded)
        return;

    int skipped = 0;
    m_populating = true;
    for (size_t i = 0; i < game->file.cheats.size(); ++i) {
        const auto &cheat = game->file.cheats[i];
        // These would overwrite something else, they are only turned on one by one.
        if (enabled && is_mismatch(compatibility(*game, cheat))) {
            skipped += !cheat.enabled;
            continue;
        }
        set_cheat_enabled(*game, i, enabled);
        if (i < game->cheat_items.size())
            game->cheat_items[i]->setCheckState(COLUMN_NAME, enabled ? Qt::Checked : Qt::Unchecked);
    }
    m_populating = false;

    update_status();
    if (skipped > 0)
        m_status->setText(m_status->text() + QStringLiteral("\n") + tr("%n cheat(s) written for another version of the game left off", "", skipped));
}

void CheatsDialog::on_item_changed(QTreeWidgetItem *item, int column) {
    if (m_populating || !item || !item->data(COLUMN_NAME, cheat_role).isValid() || (column != COLUMN_NAME))
        return;

    const auto game_index = item->data(COLUMN_NAME, game_role).toULongLong();
    if (game_index >= m_games.size())
        return;

    set_cheat_enabled(m_games[game_index], static_cast<size_t>(item->data(COLUMN_NAME, cheat_role).toULongLong()),
        item->checkState(COLUMN_NAME) == Qt::Checked);
    update_status();
}

void CheatsDialog::on_master_toggled(bool enabled) {
    if (emuenv.cfg.enable_cheats == enabled)
        return;

    emuenv.cfg.enable_cheats = enabled;
    config::serialize_config(emuenv.cfg, emuenv.cfg.config_path);

    cheat::set_enabled(emuenv.cheat, enabled, emuenv.mem,
        [this](uint32_t address, size_t size) { emuenv.kernel.invalidate_jit_cache(address, size); });
}

void CheatsDialog::on_save() {
    Game *game = selected_game();
    if (!game || !game->loaded)
        return;

    const auto path = game->file.path;
    const bool saved = is_live(*game) ? cheat::save(emuenv.cheat) : cheat::save_cheat_file(game->file);

    if (saved) {
        gui::utils::show_message_box(this, QMessageBox::Information, tr("Cheats"),
            tr("The cheats that are on were saved to %1.").arg(gui::utils::to_qt_path(path)),
            { { QStringLiteral("ok"), tr("OK"), QMessageBox::AcceptRole, true } });
    } else {
        gui::utils::show_message_box(this, QMessageBox::Warning, tr("Cheats"),
            tr("Failed to save %1. Check the log for details.").arg(gui::utils::to_qt_path(path)),
            { { QStringLiteral("ok"), tr("OK"), QMessageBox::AcceptRole, true } });
    }

    reload();
}

void CheatsDialog::on_open_file() {
    const Game *game = selected_game();
    if (!game || game->info.path.empty())
        return;

    // `.psv` is not a registered extension, so fall back to the folder when the shell refuses.
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(gui::utils::to_qt_path(game->info.path))))
        gui::utils::open_dir(game->info.path.parent_path());
}

void CheatsDialog::on_download_database() {
    if (m_download_thread)
        return;

    std::error_code error;
    if (fs::exists(emuenv.cheat_path / cheat::DATABASE_NAME, error)) {
        const auto result = gui::utils::show_message_box(this, QMessageBox::Question, tr("Cheats"),
            tr("Replace cheat.db with the latest one?"),
            { { QStringLiteral("replace"), tr("Replace"), QMessageBox::AcceptRole, true },
                { QStringLiteral("cancel"), tr("Cancel"), QMessageBox::RejectRole } },
            tr("The cheats that are on and their values are kept. Cheats you added or edited in it are not, the current file stays next to it as cheat.db.bak."));
        if (result.clicked_id != QStringLiteral("replace"))
            return;
    }

    m_download_button->setEnabled(false);
    m_download_button->setText(tr("Downloading..."));

    m_download_thread = QThread::create([self = QPointer<CheatsDialog>(this)] {
        const std::string contents = net_utils::get_web_response(cheat::DATABASE_URL);
        QMetaObject::invokeMethod(qApp, [self, contents] {
            if (self)
                self->install_database(contents); }, Qt::QueuedConnection);
    });
    connect(m_download_thread, &QThread::finished, m_download_thread, &QObject::deleteLater);
    m_download_thread->start();
}

void CheatsDialog::install_database(const std::string &contents) {
    m_download_button->setEnabled(true);
    m_download_button->setText(tr("Download cheat.db"));

    const auto show_result = [this](QMessageBox::Icon icon, const QString &text) {
        gui::utils::show_message_box(this, icon, tr("Cheats"), text, { { QStringLiteral("ok"), tr("OK"), QMessageBox::AcceptRole, true } });
    };

    const size_t game_count = cheat::count_database_games(contents);
    if (game_count == 0) {
        show_result(QMessageBox::Warning, contents.empty() ? tr("Could not download cheat.db. Please try again later.") : tr("The downloaded cheat.db is not valid."));
        return;
    }
    if (!cheat::update_database(emuenv.cheat_path / cheat::DATABASE_NAME, contents)) {
        show_result(QMessageBox::Warning, tr("Failed to save cheat.db. Check the log for details."));
        return;
    }

    if (const auto running = running_title_id(); !running.empty()) {
        cheat::reload_keeping_changes(emuenv.cheat, emuenv.cheat_path, running, emuenv.mem,
            [this](uint32_t address, size_t size) { emuenv.kernel.invalidate_jit_cache(address, size); });
    }
    reload();
    show_result(QMessageBox::Information, tr("Downloaded the cheats of %n game(s).", "", static_cast<int>(game_count)));
}

void CheatsDialog::show_added_cheat(const std::string &title_id) {
    reload();
    if (const Game *game = find_game(title_id); game && !game->file.cheats.empty())
        select_game(title_id, game->file.cheats.size() - 1);
}

void CheatsDialog::on_tree_context_menu(const QPoint &pos) {
    const auto *item = m_tree->itemAt(pos);
    const Game *game = selected_game();
    if (!item || !game)
        return;

    QMenu menu(this);
    if (selected_cheat()) {
        menu.addAction(tr("Edit Cheat..."), this, &CheatsDialog::on_edit_cheat);
        menu.addAction(tr("Copy Codes"), this, [this] { QApplication::clipboard()->setText(m_codes->toPlainText()); });
        menu.addSeparator();
    }
    menu.addAction(tr("Open Cheat File"), this, &CheatsDialog::on_open_file)->setEnabled(!game->info.path.empty());
    menu.exec(m_tree->viewport()->mapToGlobal(pos));
}

void CheatsDialog::on_edit_cheat() {
    const Game *game = selected_game();
    const auto index = selected_cheat();
    if (!game || !index || (*index >= game->file.cheats.size()))
        return;

    // Copies, a game that starts or stops while the editor is open replaces the list.
    const cheat::CheatFile file = game->file;
    const cheat::Cheat cheat = file.cheats[*index];
    const std::string title_id = game->info.title_id;
    const QString path = gui::utils::to_qt_path(file.path);

    const auto show_error = [&](const QString &text) {
        gui::utils::show_message_box(this, QMessageBox::Warning, tr("Cheats"), text,
            { { QStringLiteral("ok"), tr("OK"), QMessageBox::AcceptRole, true } });
    };

    const auto previous = cheat::read_cheat_text(file, cheat);
    if (!previous) {
        show_error(tr("%1 changed since it was read. Press Reload, then try again.").arg(path));
        return;
    }

    const QString text = QString::fromStdString(*previous);
    // Saving would replace every byte that is not UTF-8.
    if (text.toStdString() != *previous) {
        show_error(tr("%1 is not encoded in UTF-8, edit it in another editor.").arg(path));
        return;
    }

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Edit Cheat"));
    dialog.resize(620, 480);
    auto *layout = new QVBoxLayout(&dialog);
    auto *location = new QLabel(tr("%1, line %2").arg(path).arg(cheat.line_number), &dialog);
    location->setTextFormat(Qt::PlainText);
    location->setWordWrap(true);
    layout->addWidget(location);
    auto *editor = new QPlainTextEdit(text, &dialog);
    editor->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    editor->setLineWrapMode(QPlainTextEdit::NoWrap);
    layout->addWidget(editor, 1);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    // A failed save comes back to the editor, what was typed must not get lost.
    while (dialog.exec() == QDialog::Accepted) {
        if (editor->toPlainText() == text)
            return;

        if (!cheat::replace_cheat_text(file, cheat, *previous, editor->toPlainText().toStdString())) {
            show_error(tr("Failed to save %1. Check the log for details.").arg(path));
            continue;
        }

        // The values just written win over the ones picked before, the other cheats keep theirs.
        if (Game *edited = find_game(title_id); edited && (*index < edited->file.cheats.size()) && (edited->file.cheats[*index].name == cheat.name)) {
            for (size_t i = 0; i < edited->file.cheats[*index].values.size(); ++i)
                set_cheat_value(static_cast<size_t>(edited - m_games.data()), *index, i, edited->file.cheats[*index].values[i].saved_bits);
        }

        cheat::reload_edited_file(emuenv.cheat, emuenv.cheat_path, file.path, emuenv.mem,
            [this](uint32_t address, size_t size) { emuenv.kernel.invalidate_jit_cache(address, size); });
        reload();
        return;
    }
}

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

#include <gui-qt/gui_language.h>

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLibraryInfo>
#include <QLocale>
#include <QSet>
#include <QTranslator>

#include <array>
#include <memory>
#include <vector>

namespace gui::i18n {

namespace {

const std::array<UiLanguageOption, 24> k_ui_languages = { {
    { "en", "English (US)" },
    { "en-GB", "English (UK)" },
    { "ja", "日本語" },
    { "fr", "Français" },
    { "es", "Español" },
    { "de", "Deutsch" },
    { "it", "Italiano" },
    { "nl", "Nederlands" },
    { "pt-PT", "Português (Portugal)" },
    { "pt-BR", "Português (Brasil)" },
    { "ru", "Русский" },
    { "ko", "한국어" },
    { "zh-Hant", "繁體中文" },
    { "zh-Hans", "简体中文" },
    { "fi", "Suomi" },
    { "sv", "Svenska" },
    { "da", "Dansk" },
    { "no", "Norsk" },
    { "pl", "Polski" },
    { "tr", "Türkçe" },
    { "uk", "Українська" },
    { "id", "Bahasa Indonesia" },
    { "ms", "Bahasa Melayu" },
    { "ar", "العربية" },
} };

std::unique_ptr<QTranslator> s_translator;
std::unique_ptr<QTranslator> s_qt_translator;

static QStringList translation_search_paths(const fs::path &static_assets_path) {
    return {
        QString::fromStdString(fs_utils::path_to_utf8(static_assets_path / "translations")),
        QString::fromStdString(fs_utils::path_to_utf8(static_assets_path / "../Resources/translations")),
    };
}

static QSet<QString> available_translation_tags(const fs::path &static_assets_path) {
    const QString prefix = QStringLiteral("vita3k_");

    QSet<QString> tags;
    for (const QString &path : translation_search_paths(static_assets_path)) {
        const QDir dir(path);
        const auto entries = dir.entryList({ QStringLiteral("vita3k_*.qm"), QStringLiteral("vita3k_*.ts") }, QDir::Files);
        for (const QString &entry : entries) {
            QString tag = QFileInfo(entry).completeBaseName();
            if (!tag.startsWith(prefix))
                continue;

            tag.remove(0, prefix.size());
            tag.replace(QLatin1Char('_'), QLatin1Char('-'));
            tags.insert(tag);
        }
    }

    return tags;
}

static void install_qt_catalog(QApplication &app, const QLocale &locale, const fs::path &static_assets_path) {
    QStringList paths = translation_search_paths(static_assets_path);
    paths.append(QLibraryInfo::path(QLibraryInfo::TranslationsPath));

    auto translator = std::make_unique<QTranslator>();
    for (const QString &path : paths) {
        if (translator->load(locale, QStringLiteral("qt"), QStringLiteral("_"), path)) {
            s_qt_translator = std::move(translator);
            app.installTranslator(s_qt_translator.get());
            return;
        }
    }
}

// Loads the catalog of the first language in `ui_languages` that has one. English is the source text and has no
// catalog of its own (en_GB aside), so an English language without a catalog ends the search instead of letting a
// less preferred language take over.
static bool load_first_catalog(QTranslator &translator, const QStringList &ui_languages, const QStringList &paths, QLocale &locale) {
    for (const QString &language : ui_languages) {
        locale = QLocale(language);
        for (const QString &path : paths) {
            if (translator.load(locale, QStringLiteral("vita3k"), QStringLiteral("_"), path))
                return true;
        }
        if (locale.language() == QLocale::English)
            return false;
    }

    return false;
}

} // namespace

std::span<const UiLanguageOption> ui_language_options(const fs::path &static_assets_path) {
    static std::vector<UiLanguageOption> available_languages;

    available_languages.clear();

    const QSet<QString> tags = available_translation_tags(static_assets_path);
    for (const auto &language : k_ui_languages) {
        const QString tag = QString::fromUtf8(language.tag.data(), static_cast<int>(language.tag.size()));
        if (language.tag == "en" || tags.contains(tag))
            available_languages.push_back(language);
    }

    return available_languages;
}

QString language_name(std::string_view tag) {
    for (const auto &language : k_ui_languages) {
        if (language.tag == tag)
            return QString::fromUtf8(language.native_name.data(), static_cast<int>(language.native_name.size()));
    }

    return QString::fromUtf8(tag.data(), static_cast<int>(tag.size()));
}

bool apply_ui_language(QApplication &app, std::string_view configured_tag, const fs::path &static_assets_path) {
    for (auto *translator : { &s_translator, &s_qt_translator }) {
        if (*translator) {
            app.removeTranslator(translator->get());
            translator->reset();
        }
    }

    s_translator = std::make_unique<QTranslator>();

    const QStringList ui_languages = configured_tag.empty()
        ? QLocale::system().uiLanguages()
        : QStringList{ QString::fromUtf8(configured_tag.data(), static_cast<int>(configured_tag.size())) };

    QLocale locale;
    if (load_first_catalog(*s_translator, ui_languages, translation_search_paths(static_assets_path), locale)) {
        app.installTranslator(s_translator.get());
        install_qt_catalog(app, locale, static_assets_path);
        return true;
    }

    s_translator.reset();
    return false;
}

} // namespace gui::i18n

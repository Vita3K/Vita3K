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

#include <util/fs.h>

#include <gtest/gtest.h>

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QLocale>
#include <QTemporaryDir>

#include <map>
#include <string>
#include <utility>

namespace {

// A compiled catalog (.qm) with one message, "none" -> the two letters in `name`, so that a test can tell which one is loaded
QByteArray make_catalog(const char *name) {
    return QByteArray::fromHex("3cb86418caef9c95cd211cbf60a1bddd42000000080007564500000000690000002c030000000400")
        + name[0] + '\0' + name[1]
        + QByteArray::fromHex("08000000000600000004") + "none"
        + QByteArray::fromHex("070000000f") + "GuiLanguageTest" + '\1';
}

// French and British English are in the first catalog directory and German is in the second one. English itself has no
// catalog, the way it is in the shipped translations.
class GuiLanguageTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        qputenv("QT_QPA_PLATFORM", "offscreen");

        static int argc = 1;
        static char name[] = "gui-language-tests";
        static char *argv[] = { name, nullptr };
        s_app = new QApplication(argc, argv);

        s_assets = new QTemporaryDir;
        ASSERT_TRUE(s_assets->isValid());
        ASSERT_TRUE(QDir(s_assets->path()).mkpath(QStringLiteral("assets/translations")));
        ASSERT_TRUE(QDir(s_assets->path()).mkpath(QStringLiteral("Resources/translations")));
        for (const auto &[file, name] : { std::pair{ "assets/translations/vita3k_fr.qm", "fr" },
                 std::pair{ "assets/translations/vita3k_en_GB.qm", "GB" },
                 std::pair{ "Resources/translations/vita3k_de.qm", "de" } }) {
            QFile catalog(s_assets->filePath(QLatin1String(file)));
            ASSERT_TRUE(catalog.open(QIODevice::WriteOnly));
            catalog.write(make_catalog(name));
        }
    }

    static void TearDownTestSuite() {
        delete s_assets;
        s_assets = nullptr;
        delete s_app;
        s_app = nullptr;
    }

    // Returns the name of the catalog that got loaded, or "none"
    static std::string apply(std::string_view tag) {
        const fs::path assets = fs_utils::utf8_to_path(s_assets->filePath(QStringLiteral("assets")).toStdString());
        const bool loaded = gui::i18n::apply_ui_language(*s_app, tag, assets);
        const std::string catalog = QCoreApplication::translate("GuiLanguageTest", "none").toStdString();
        EXPECT_EQ(loaded, catalog != "none");
        return catalog;
    }

    static inline QApplication *s_app = nullptr;
    static inline QTemporaryDir *s_assets = nullptr;
};

} // namespace

TEST_F(GuiLanguageTest, ConfiguredTag) {
    EXPECT_EQ(apply("fr"), "fr");
    EXPECT_EQ(apply("en-GB"), "GB");
    EXPECT_EQ(apply("de"), "de");
    // English has no catalog, and neither has Swahili
    EXPECT_EQ(apply("en"), "none");
    EXPECT_EQ(apply("en-CA"), "none");
    EXPECT_EQ(apply("sw"), "none");
}

// Qt builds the system's language list from $LANGUAGE on Linux (see add_test in CMakeLists.txt), once per process.
TEST_F(GuiLanguageTest, SystemLanguages) {
#ifndef Q_OS_LINUX
    GTEST_SKIP() << "the system languages can only be set through $LANGUAGE on Linux";
#else
    // $LANGUAGE -> the catalog that gets loaded
    const std::map<std::string, std::string> expected = {
        { "en_CA:fr_CA", "none" }, // English is preferred and has no catalog: keep the built-in English
        { "en_GB:fr_FR", "GB" }, // en_GB has its own catalog
        { "sw_KE:fr_CA", "fr" }, // Swahili has none and is not English: the next language is used
        { "de_DE:fr_FR", "de" }, // German is preferred, even though the first directory has only French
    };

    const auto it = expected.find(qgetenv("LANGUAGE").toStdString());
    if (it == expected.end())
        GTEST_SKIP() << "unexpected $LANGUAGE: " << qgetenv("LANGUAGE").toStdString();

    EXPECT_EQ(apply(""), it->second) << QLocale::system().uiLanguages().join(QLatin1Char(',')).toStdString();
#endif
}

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

namespace {

// The assets hold a French and a British English catalog, the way the shipped translations do (English itself has none).
// A .qm file that holds just the magic number is a valid, empty catalog.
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
        ASSERT_TRUE(QDir(s_assets->path()).mkpath(QStringLiteral("translations")));
        for (const char *file : { "vita3k_fr.qm", "vita3k_en_GB.qm" }) {
            QFile catalog(QDir(s_assets->path()).filePath(QStringLiteral("translations/") + QLatin1String(file)));
            ASSERT_TRUE(catalog.open(QIODevice::WriteOnly));
            catalog.write(QByteArray::fromHex("3cb86418caef9c95cd211cbf60a1bddd"));
        }
    }

    static void TearDownTestSuite() {
        delete s_assets;
        s_assets = nullptr;
        delete s_app;
        s_app = nullptr;
    }

    static bool apply(std::string_view tag) {
        return gui::i18n::apply_ui_language(*s_app, tag, fs_utils::utf8_to_path(s_assets->path().toStdString()));
    }

    static inline QApplication *s_app = nullptr;
    static inline QTemporaryDir *s_assets = nullptr;
};

} // namespace

TEST_F(GuiLanguageTest, ConfiguredTag) {
    EXPECT_TRUE(apply("fr"));
    EXPECT_TRUE(apply("en-GB"));
    // English has no catalog, and neither has German
    EXPECT_FALSE(apply("en"));
    EXPECT_FALSE(apply("en-CA"));
    EXPECT_FALSE(apply("de"));
}

// Qt builds the system's language list from $LANGUAGE on Linux (see add_test in CMakeLists.txt), once per process.
TEST_F(GuiLanguageTest, SystemLanguages) {
#ifndef Q_OS_LINUX
    GTEST_SKIP() << "the system languages can only be set through $LANGUAGE on Linux";
#else
    // $LANGUAGE -> whether a catalog gets loaded
    const std::map<std::string, bool> expected = {
        { "en_CA:fr_CA", false }, // English is preferred and has no catalog: keep the built-in English
        { "en_GB:fr_FR", true }, // en_GB has its own catalog
        { "sw_KE:fr_CA", true }, // Swahili has none and is not English: the next language is used
    };

    const auto it = expected.find(qgetenv("LANGUAGE").toStdString());
    if (it == expected.end())
        GTEST_SKIP() << "unexpected $LANGUAGE: " << qgetenv("LANGUAGE").toStdString();

    EXPECT_EQ(apply(""), it->second) << QLocale::system().uiLanguages().join(QLatin1Char(',')).toStdString();
#endif
}

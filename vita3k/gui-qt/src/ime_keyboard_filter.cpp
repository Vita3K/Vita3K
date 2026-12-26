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

#include <gui-qt/ime_keyboard_filter.h>

#include <emuenv/state.h>
#include <ime/functions.h>

#include <QEvent>
#include <QGuiApplication>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QWindow>

#include <mutex>

ImeKeyboardFilter::ImeKeyboardFilter(EmuEnvState &emuenv, QObject *parent)
    : QObject(parent)
    , m_emuenv(emuenv) {
}

bool ImeKeyboardFilter::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() != QEvent::InputMethod && event->type() != QEvent::KeyPress && event->type() != QEvent::KeyRelease)
        return QObject::eventFilter(watched, event);

    const auto dialog_ime = get_ime_dialog_editor(m_emuenv);
    auto &ime = dialog_ime ? *dialog_ime : m_emuenv.ime;
    if (!dialog_ime) {
        std::lock_guard lock(ime.mutex);
        if (!ime.state)
            return QObject::eventFilter(watched, event);
    }

    switch (event->type()) {
    case QEvent::InputMethod: {
        auto *im_event = static_cast<QInputMethodEvent *>(event);
        const QString commit = im_event->commitString();
        const QString preedit = im_event->preeditString();

        std::lock_guard lock(ime.mutex);

        if (!commit.isEmpty()) {
            const std::u16string text(reinterpret_cast<const char16_t *>(commit.utf16()),
                static_cast<size_t>(commit.size()));
            ime_commit_text(ime, text);
        }

        if (!preedit.isEmpty()) {
            const std::u16string pre(reinterpret_cast<const char16_t *>(preedit.utf16()),
                static_cast<size_t>(preedit.size()));
            int cursor = -1;
            for (const auto &attribute : im_event->attributes()) {
                if (attribute.type == QInputMethodEvent::Cursor) {
                    cursor = attribute.start;
                    break;
                }
            }
            ime_set_preedit(ime, pre, cursor);
        } else if (commit.isEmpty()) {
            ime_set_preedit(ime, u"");
        }

        return true;
    }

    case QEvent::KeyPress: {
        auto *ke = static_cast<QKeyEvent *>(event);

        if (QGuiApplication::inputMethod()->isVisible()
            && !ke->text().isEmpty()
            && ke->key() != Qt::Key_Delete
            && ke->key() != Qt::Key_Backspace
            && ke->key() != Qt::Key_Return
            && ke->key() != Qt::Key_Enter
            && ke->key() != Qt::Key_Escape
            && ke->key() != Qt::Key_Left
            && ke->key() != Qt::Key_Right) {
            return QObject::eventFilter(watched, event);
        }

        switch (ke->key()) {
        case Qt::Key_Delete: {
            std::lock_guard lock(ime.mutex);
            ime_delete_forward(ime);
            return true;
        }
        case Qt::Key_Backspace: {
            std::lock_guard lock(ime.mutex);
            ime_backspace(ime);
            return true;
        }

        case Qt::Key_Return:
        case Qt::Key_Enter:
            submit_current_ime(m_emuenv);
            return true;

        case Qt::Key_Escape:
            dismiss_current_ime(m_emuenv);
            return true;

        case Qt::Key_Left: {
            std::lock_guard lock(ime.mutex);
            ime_cursor_left(ime);
            return true;
        }

        case Qt::Key_Right: {
            std::lock_guard lock(ime.mutex);
            ime_cursor_right(ime);
            return true;
        }

        default: {
            const QString text = ke->text();
            if (!text.isEmpty()) {
                std::lock_guard lock(ime.mutex);
                const std::u16string u16(reinterpret_cast<const char16_t *>(text.utf16()),
                    static_cast<size_t>(text.size()));
                ime_commit_text(ime, u16);
                return true;
            }
            break;
        }
        }

        return true;
    }

    case QEvent::KeyRelease:
        // block key releases when ime active
        return true;

    default:
        break;
    }

    return QObject::eventFilter(watched, event);
}

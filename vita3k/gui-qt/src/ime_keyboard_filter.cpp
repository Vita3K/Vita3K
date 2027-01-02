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
#include <QInputMethodEvent>
#include <QKeyEvent>

#include <mutex>

ImeKeyboardFilter::ImeKeyboardFilter(EmuEnvState &emuenv, QObject *parent)
    : QObject(parent)
    , m_emuenv(emuenv) {
}

bool ImeKeyboardFilter::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::FocusOut) {
        m_preedit_session.reset();
        m_preedit_dialog.reset();
    }

    if (event->type() != QEvent::InputMethod && event->type() != QEvent::KeyPress && event->type() != QEvent::KeyRelease)
        return QObject::eventFilter(watched, event);

    const auto dialog_ime = get_ime_dialog_editor(m_emuenv);
    auto &ime = dialog_ime ? *dialog_ime : m_emuenv.ime;
    // The guest can switch editors without a Qt focus change. Track the
    // host composition before the guest has polled its preedit event.
    std::unique_lock lock(ime.mutex);
    if (dialog_ime) {
        m_preedit_session.reset();
    } else {
        m_preedit_dialog.reset();
        if (!ime.state) {
            m_preedit_session.reset();
            return QObject::eventFilter(watched, event);
        }
    }

    switch (event->type()) {
    case QEvent::InputMethod: {
        auto *im_event = static_cast<QInputMethodEvent *>(event);
        const QString commit = im_event->commitString();
        const QString preedit = im_event->preeditString();
        if (dialog_ime) {
            if (preedit.isEmpty())
                m_preedit_dialog.reset();
            else
                m_preedit_dialog = dialog_ime;
        } else if (preedit.isEmpty()) {
            m_preedit_session.reset();
        } else {
            m_preedit_session = ime.session_id;
        }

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

        switch (ke->key()) {
        case Qt::Key_Delete: {
            ime_delete_forward(ime);
            return true;
        }
        case Qt::Key_Backspace: {
            ime_backspace(ime);
            return true;
        }

        case Qt::Key_Return:
        case Qt::Key_Enter:
            lock.unlock();
            submit_current_ime(m_emuenv);
            return true;

        case Qt::Key_Escape:
            lock.unlock();
            dismiss_current_ime(m_emuenv);
            return true;

        case Qt::Key_Left: {
            ime_cursor_left(ime);
            return true;
        }

        case Qt::Key_Right: {
            ime_cursor_right(ime);
            return true;
        }

        default: {
            QString text = ke->text();
            if (ke->key() == Qt::Key_Space && text.isEmpty()) {
                if (ke->modifiers() != Qt::NoModifier)
                    return QObject::eventFilter(watched, event);
                text = QStringLiteral(" ");
            }
            if (text.isEmpty())
                return true;

            // Chinese IMEs can stay visible while passing digits and punctuation
            // directly to Qt. Only defer to the candidate list during composition.
            const auto modifiers = ke->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier);
#ifdef Q_OS_MACOS
            // Option produces printable text on macOS.
            const bool shortcut = modifiers && modifiers != Qt::AltModifier;
#else
            // AltGr can be reported as Ctrl+Alt on Windows.
            const bool shortcut = modifiers && modifiers != (Qt::ControlModifier | Qt::AltModifier);
#endif
            const bool preediting = dialog_ime ? m_preedit_dialog.lock() == dialog_ime : m_preedit_session == ime.session_id;
            if (preediting || shortcut || text.front().category() == QChar::Other_Control)
                return QObject::eventFilter(watched, event);

            ime_commit_text(ime, text.toStdU16String());
            return true;
        }
        }
    }

    default:
        break;
    }

    return QObject::eventFilter(watched, event);
}

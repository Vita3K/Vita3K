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

#include <QObject>

#include <cstdint>
#include <memory>
#include <optional>

struct EmuEnvState;
struct Ime;

class ImeKeyboardFilter : public QObject {
    Q_OBJECT

public:
    explicit ImeKeyboardFilter(EmuEnvState &emuenv, QObject *parent = nullptr);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    EmuEnvState &m_emuenv;
    std::optional<uint64_t> m_preedit_session;
    std::weak_ptr<Ime> m_preedit_dialog;
};

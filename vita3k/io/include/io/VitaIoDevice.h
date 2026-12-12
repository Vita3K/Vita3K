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

#include <boost/describe/enum.hpp>
#include <boost/describe/enum_from_string.hpp>
#include <boost/describe/enum_to_string.hpp>

enum class VitaIoDevice : int {
    addcont0 = 0,
    app0,
    cache0,
    host0,
    gro0,
    grw0,
    imc0,
    music0,
    os0,
    pd0,
    photo0,
    sa0,
    savedata0,
    savedata1,
    sd0,
    tm0,
    tty0,
    tty1,
    tty2,
    tty3,
    ud0,
    uma0,
    ur0,
    ux0,
    vd0,
    video0,
    vs0,
    xmc0,
    _INVALID = -1
};

BOOST_DESCRIBE_ENUM(VitaIoDevice,
    addcont0,
    app0,
    cache0,
    host0,
    gro0,
    grw0,
    imc0,
    music0,
    os0,
    pd0,
    photo0,
    sa0,
    savedata0,
    savedata1,
    sd0,
    tm0,
    tty0,
    tty1,
    tty2,
    tty3,
    ud0,
    uma0,
    ur0,
    ux0,
    vd0,
    video0,
    vs0,
    xmc0,
    _INVALID)

enum class VitaPartition : int {
    os0 = 0,
    vs0,
    vd0,
    tm0,
    ur0,
    ud0,
    sa0,
    pd0,
    ux0,
    imc0,
    xmc0,
    gro0,
    grw0,
    _INVALID = -1
};

BOOST_DESCRIBE_ENUM(VitaPartition,
    os0,
    vs0,
    vd0,
    tm0,
    ur0,
    ud0,
    sa0,
    pd0,
    ux0,
    imc0,
    xmc0,
    gro0,
    grw0,
    _INVALID)

enum class VitaDrive : int {
    addcont0 = 0,
    app0,
    cache0,
    host0,
    music0,
    photo0,
    savedata0,
    savedata1,
    sd0,
    uma0,
    video0,
    _INVALID = -1
};

BOOST_DESCRIBE_ENUM(VitaDrive,
    addcont0,
    app0,
    cache0,
    host0,
    music0,
    photo0,
    savedata0,
    savedata1,
    sd0,
    uma0,
    video0,
    _INVALID)

enum class VitaBlockDevice : int {
    internal_flash = 0,
    memory_card,
    game_card,
    usb,
    sd,
    _INVALID = -1
};

BOOST_DESCRIBE_ENUM(VitaBlockDevice,
    internal_flash,
    memory_card,
    game_card,
    usb,
    sd,
    _INVALID)

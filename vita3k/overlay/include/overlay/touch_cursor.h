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

#include <overlay/controls.h>
#include <overlay/overlay.h>

namespace overlay {

// Pointer of the touch input driven with the gamepad right stick (see stick-touch-pointer).
struct touch_cursor : public overlay {
    touch_cursor();

    // x and y are normalized (0..1) positions on the touchscreen
    void update(float x, float y, bool pressed, bool rear = false);

    compiled_resource get_compiled() override;

private:
    ellipse m_outline;
    ellipse m_fill;
    ellipse m_dot;

    static constexpr uint16_t k_radius = 11;
    static constexpr uint16_t k_border = 2;
    static constexpr uint16_t k_dot_radius = 2;
};

} // namespace overlay

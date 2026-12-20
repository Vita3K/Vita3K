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

#include <overlay/touch_cursor.h>

#include <algorithm>

namespace overlay {

touch_cursor::touch_cursor() {
    visible = true;

    m_outline.set_size(k_radius * 2, k_radius * 2);
    m_outline.back_color = { 0.f, 0.f, 0.f, 0.75f };

    m_fill.set_size((k_radius - k_border) * 2, (k_radius - k_border) * 2);

    m_dot.set_size(k_dot_radius * 2, k_dot_radius * 2);
    m_dot.back_color = { 0.f, 0.f, 0.f, 0.9f };

    update(0.5f, 0.5f, false);
}

void touch_cursor::update(float x, float y, bool pressed, bool rear) {
    const int16_t cx = static_cast<int16_t>(std::clamp(x, 0.f, 1.f) * virtual_width);
    const int16_t cy = static_cast<int16_t>(std::clamp(y, 0.f, 1.f) * virtual_height);

    // white ring, orange while the front screen is touched, blue while the rear touchpad is touched
    m_fill.back_color = pressed ? color4f{ 1.f, 0.6f, 0.1f, 0.85f } : rear ? color4f{ 0.2f, 0.55f, 1.f, 0.85f }
                                                                           : color4f{ 1.f, 1.f, 1.f, 0.55f };

    m_outline.set_pos(static_cast<int16_t>(cx - k_radius), static_cast<int16_t>(cy - k_radius));
    m_fill.set_pos(static_cast<int16_t>(cx - k_radius + k_border), static_cast<int16_t>(cy - k_radius + k_border));
    m_dot.set_pos(static_cast<int16_t>(cx - k_dot_radius), static_cast<int16_t>(cy - k_dot_radius));
}

compiled_resource touch_cursor::get_compiled() {
    compiled_resource result;
    if (!visible)
        return result;

    result.add(m_outline.get_compiled());
    result.add(m_fill.get_compiled());
    result.add(m_dot.get_compiled());
    return result;
}

} // namespace overlay

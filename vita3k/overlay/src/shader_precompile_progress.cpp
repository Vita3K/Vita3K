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

#include <lang/state.h>
#include <overlay/font.h>
#include <overlay/shader_precompile_progress.h>
#include <overlay/types.h>

#include <fmt/format.h>

#include <algorithm>

namespace overlay {

shader_precompile_progress::shader_precompile_progress() {
    visible = true;

    m_bg_dimmer.set_pos(0, 0);
    m_bg_dimmer.set_size(virtual_width, virtual_height);
    m_bg_dimmer.back_color = { 0.f, 0.f, 0.f, 1.f };
    m_bg_dimmer.border_radius = 0;

    m_bg_image.set_pos(0, 0);
    m_bg_image.set_size(virtual_width, virtual_height);

    m_card.back_color = { 0.059f, 0.059f, 0.059f, 0.784f }; // rgba(15,15,15,200)
    m_card.border_radius = k_card_radius;

    for (int i = 0; i < 2; i++) {
        stage_row &row = m_rows[i];
        row.title.fore_color = { 0.863f, 0.863f, 0.863f, 1.f }; // rgb(220,220,220)
        row.title.back_color = { 0.f, 0.f, 0.f, 0.f };
        row.title.set_font(default_font_name, k_title_font);
        row.title.align_text(overlay_element::left);
        row.title.set_text(lang::get(i == static_cast<int>(stage::loading) ? lang::str::loading_shaders : lang::str::compiling_shaders));
        row.title.auto_resize();

        row.count.fore_color = { 0.627f, 0.627f, 0.627f, 1.f }; // rgb(160,160,160)
        row.count.back_color = { 0.f, 0.f, 0.f, 0.f };
        row.count.set_font(default_font_name, k_count_font);
        row.count.align_text(overlay_element::right);

        row.track.back_color = { 0.235f, 0.235f, 0.235f, 1.f }; // rgb(60,60,60)
        row.track.border_radius = 2;

        row.fill.back_color = { 1.f, 1.f, 1.f, 0.863f }; // rgba(255,255,255,220)
        row.fill.border_radius = 2;
    }

    layout();
}

void shader_precompile_progress::set_progress(stage current_stage, int done, int total) {
    stage_row &row = m_rows[static_cast<int>(current_stage)];
    row.done = done;
    row.total = total;
    row.started = true;
    // loading is over once the programs compile
    if (current_stage == stage::compiling && m_rows[0].started)
        m_rows[0].done = m_rows[0].total;

    if (total > 0) {
        row.count.set_text(fmt::format("{} / {}", done, total));
        row.count.auto_resize();
    }

    layout();
}

void shader_precompile_progress::set_background_only() {
    m_background_only = true;
    for (stage_row &row : m_rows) {
        row.done = 0;
        row.total = 0;
        row.started = false;
    }
}

void shader_precompile_progress::set_background_image(std::unique_ptr<image_info> img) {
    m_bg_data = std::move(img);
    if (m_bg_data) {
        m_bg_image.set_raw_image(m_bg_data.get());
        m_bg_dimmer.back_color = { 0.f, 0.f, 0.f, 0.f };
    } else {
        m_bg_image.clear_image();
        m_bg_dimmer.back_color = { 0.f, 0.f, 0.f, 1.f };
    }
}

void shader_precompile_progress::layout() {
    const uint16_t card_w = virtual_width * 5 / 8;
    const int16_t card_x = static_cast<int16_t>((virtual_width - card_w) / 2);
    const int16_t card_y = static_cast<int16_t>((virtual_height - k_card_h) / 2);

    m_card.set_pos(card_x, card_y);
    m_card.set_size(card_w, k_card_h);

    const int16_t text_x = static_cast<int16_t>(card_x + k_text_margin);
    const uint16_t text_area_w = card_w - k_text_margin * 2;
    for (int i = 0; i < 2; i++) {
        stage_row &row = m_rows[i];
        const int16_t row_y = static_cast<int16_t>(card_y + 12 + i * k_row_h);

        row.title.set_pos(text_x, row_y);
        row.title.set_size(text_area_w, 22);

        const uint16_t count_w = row.count.w > 0 ? row.count.w : 60;
        row.count.set_pos(static_cast<int16_t>(card_x + card_w - k_text_margin - count_w), row_y);
        row.count.set_size(count_w, 22);

        const int16_t bar_y = static_cast<int16_t>(row_y + 26);
        row.track.set_pos(text_x, bar_y);
        row.track.set_size(text_area_w, k_bar_h);

        const uint16_t fill_w = row.total > 0 ? static_cast<uint16_t>(text_area_w * std::min(row.done, row.total) / row.total) : 0;
        row.fill.set_pos(text_x, bar_y);
        row.fill.set_size(fill_w, k_bar_h);
    }
}

compiled_resource shader_precompile_progress::get_compiled() {
    compiled_resource result;

    if (!visible)
        return result;

    if (m_bg_data) {
        result.add(m_bg_image.get_compiled());
    }

    if (m_background_only || (!m_rows[0].started && !m_rows[1].started))
        return result;

    if (!m_bg_data) {
        result.add(m_bg_dimmer.get_compiled());
    }

    result.add(m_card.get_compiled());

    for (stage_row &row : m_rows) {
        result.add(row.title.get_compiled());
        if (row.total > 0)
            result.add(row.count.get_compiled());
        result.add(row.track.get_compiled());
        if (row.fill.w > 0)
            result.add(row.fill.get_compiled());
    }

    return result;
}

} // namespace overlay

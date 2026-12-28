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

#include <gxm/functions.h>
#include <gxm/types.h>
#include <shader/usse_types.h>

#include <tuple>

namespace shader {

// Set in the format of a texture in the hints when the image bound for it has another one, as a replacement can.
// No format has this bit.
constexpr uint32_t REPLACED_TEXTURE = 1;

usse::GenericType translate_generic_type(const gxp::GenericParameterType &type);
std::tuple<usse::DataType, std::string> get_parameter_type_store_and_name(const SceGxmParameterType &type);
usse::ProgramInput get_program_input(const SceGxmProgram &program);
usse::DataType get_texture_component_type(SceGxmTextureFormat format);
uint8_t get_texture_component_count(SceGxmTextureFormat format);
// Whether a Vita samples the texture into halves as the low byte of its texels, read as U8 or S8
bool has_low_byte_halves(SceGxmTextureFormat format);

} // namespace shader

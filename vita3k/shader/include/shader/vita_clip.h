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

#include <SPIRV/SpvBuilder.h>

namespace shader {

// The arithmetic of the clipper of a PS Vita, measured on one through the depth it stores for the corners its guard
// band makes (see create_vita_iterator_geometry_shader). The values are floats, or vectors of them; a zero is +0, and
// what has no finite value is not handled.

// The functions of the shader these are computed by, made when first called
struct VitaClipArithmetic {
    spv::Function *multiply = nullptr;
    spv::Function *add = nullptr;
    spv::Function *reciprocal = nullptr;
    // A 32-bit unsigned integer that is 0, which whoever compiles the shader cannot tell: the multiplier and the adder
    // add it to the counts of their loops, which are then not written out for each count (see vita_clip.cpp). Set by
    // who calls them, in the function they are called from; without one the counts are constants.
    spv::Id zero = spv::NoResult;
};

// x times y. Of the 24 by 24 partial products of the mantissas, those of the columns 18 and up are summed, 25 is added
// in units of column 18 in place of the others, and the sum is cut to 24 bits.
spv::Id create_vita_clip_multiply(spv::Builder &b, VitaClipArithmetic &arithmetic, spv::Id x, spv::Id y);

// x plus y. The smaller one is aligned to half a unit of the larger one and what is below is dropped, they are added
// or subtracted, and the sum is cut to 24 bits.
spv::Id create_vita_clip_add(spv::Builder &b, spv::Id glsl, VitaClipArithmetic &arithmetic, spv::Id x, spv::Id y);

// 1 / x for a float x that is not 0: 24 bits from a curve of the second degree in each of 128 ranges of the
// mantissa. It is the exact reciprocal cut to 24 bits, or one unit more.
spv::Id create_vita_clip_reciprocal(spv::Builder &b, VitaClipArithmetic &arithmetic, spv::Id x);

} // namespace shader

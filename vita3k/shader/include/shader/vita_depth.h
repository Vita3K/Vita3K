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

#include <array>

namespace shader {

// The depth of a pixel of a triangle as a PS Vita computes it, measured on one (see vita_depth.cpp).
//
// What the geometry shader gives the fragment shader for a triangle, as three vectors of four 32-bit integers: from the
// positions of its corners on the surface (x and y in pixels, snapped to 16ths, and w), their depths, and the depth
// bias of the draw (a 32-bit integer: the 5 bits of its factor, and those of its units above them). A negative depth
// tells that the triangle keeps the depth of the host.
std::array<spv::Id, 3> create_vita_depth_setup(spv::Builder &b, spv::Id glsl, const std::array<spv::Id, 3> &positions, const std::array<spv::Id, 3> &depths, spv::Id bias);

// The depth at the pixel (two 32-bit integers) from what create_vita_depth_setup gave. valid is false for a triangle
// which is not computed so (it is clipped, or flat), which keeps the depth of the host.
spv::Id create_vita_depth(spv::Builder &b, spv::Id glsl, const std::array<spv::Id, 3> &setup, spv::Id pixel, spv::Id &valid);

// The value of an input of a fragment program at a pixel as a PS Vita computes it, measured on one (see vita_depth.cpp).
//
// What is the same for all the inputs of a triangle in a 32x32 tile: from the corners of the triangle, as 32-bit
// integers in 16ths of a pixel from the top left corner of the tile.
struct VitaTileSetup {
    // twice the area of the triangle each corner makes with the corner of the tile (64 bits), positive inside
    std::array<spv::Id, 3> weights{};
    // how much each of them changes a 16th of a pixel across and down (64 bits)
    std::array<spv::Id, 3> across{}, down{};
    // 1 / twice the area of the triangle: 24 bits (64-bit integer) times 2^exponent
    spv::Id reciprocal = spv::NoResult;
    spv::Id reciprocal_exponent = spv::NoResult;
    // false for a flat triangle
    spv::Id valid = spv::NoResult;
};
VitaTileSetup create_vita_tile_setup(spv::Builder &b, spv::Id glsl, const std::array<spv::Id, 3> &x, const std::array<spv::Id, 3> &y);

// What a Vita multiplies the values at the corners by: the weights of a setup, then their steps across and down, each as
// 24 bits (64-bit integer) times 2^exponent with a sign, and whether it is 0.
struct VitaTileWeights {
    std::array<std::array<spv::Id, 3>, 3> bits{}, exponent{}, negative{}, none{};
};
// With over_w (three floats, 1 / w at each corner), each weight is first multiplied by the one of its corner: a Vita
// does not multiply an input by 1 / w at the corner, but by 1 / w times the weight (see vita_depth.cpp).
VitaTileWeights create_vita_tile_weights(spv::Builder &b, spv::Id glsl, const VitaTileSetup &setup, const std::array<spv::Id, 3> *over_w);
// the weights x where condition is true, y elsewhere: both have to be of the same setup
VitaTileWeights select_vita_tile_weights(spv::Builder &b, spv::Id condition, const VitaTileWeights &x, const VitaTileWeights &y);

// The value at the pixel dx, dy (32-bit integers, 0 to 31) of the tile, from the values at the corners of the triangle
// (floats). valid is false when it is not computed so (a value which is not finite, a value of 0 at the corner of the
// tile, slopes too steep for it): the caller then interpolates otherwise.
spv::Id create_vita_tile_value(spv::Builder &b, spv::Id glsl, const VitaTileSetup &setup, const VitaTileWeights &weights, const std::array<spv::Id, 3> &values, spv::Id dx, spv::Id dy, spv::Id &valid);

// What the calls of create_vita_perspective_division of a shader share, as variables made by the first call: the table
// of the curves, and the reciprocal of 1 / w, which is the same for every input of a pixel
struct VitaPerspectiveTables {
    spv::Id curves = spv::NoResult;
    spv::Id reciprocal = spv::NoResult;
};

// With perspective, a Vita interpolates an input over w, and 1 / w, and divides one by the other at each pixel: with a
// reciprocal of 16 bits from a curve of the second degree and its own multiplier, both measured on one (see vita_depth.cpp). value is a
// float or a vector of them, cut to 16 significant bits like reciprocal_w. valid is false when it is not computed so:
// reciprocal_w is not a positive float, a value is not finite, a result does not fit a float. Every call with the same
// tables has to be given the same reciprocal_w, and the first one has to come before the others in the function.
spv::Id create_vita_perspective_division(spv::Builder &b, spv::Id value, spv::Id reciprocal_w, VitaPerspectiveTables &tables, spv::Id &valid);

} // namespace shader

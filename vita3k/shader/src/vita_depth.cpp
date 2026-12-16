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

// The depth a PS Vita gives a pixel of a triangle, from the depth buffers read back from one.
//
// With the corners (x_i, y_i) snapped to 16ths of a pixel and their depths z_i (floats), and w_i(X, Y) the edge
// function opposite corner i, their sum being twice the area:
// - the reciprocal of the area comes from a table of 128 quadratics, indexed by the 7 bits under its leading one
// - a 32x32 tile takes K = (z_0 w_0 + z_1 w_1 + z_2 w_2) / area at its top left corner (X, Y), and the triangle the
//   slopes A and B, the same sum with the steps of the edge functions across and down. The products are those of a
//   multiplier that drops its low partial products, the sum keeps 28 bits, and all three are rounded to 24 bits
// - a pixel (dx, dy) of the tile takes K + A (dx + 0.5) + B (dy + 0.5), with A and B cut to 512ths of the last bit
//   of K, cut to a float toward zero
//
// Everything is integers: a value is a 64-bit mantissa and the exponent of its last bit.

#include <shader/vita_depth.h>

#include <shader/usse_utilities.h>

#include <SPIRV/GLSL.std.450.h>

#include <cstdint>
#include <vector>

namespace shader {

namespace {

// The quadratic of each segment of the reciprocal: for a mantissa d of 24 bits (2^23 <= d < 2^24) whose bits 16 to 22
// are the segment and x its 16 low bits, the reciprocal 2^47 / d as 25 bits is
// floor(2^32 / (d >> 16)) + ((c0 2^30 - c1 x 2^15 + c2 x^2) >> 33)
constexpr int32_t RECIPROCAL_SEGMENTS[128][3] = {
    { -1, 1048539, 4048 },
    { -1, 1032346, 3955 },
    { 7, 1016526, 3865 },
    { 6, 1001065, 3777 },
    { -1, 985955, 3692 },
    { 0, 971188, 3611 },
    { 5, 956745, 3530 },
    { 3, 942623, 3452 },
    { 6, 928813, 3377 },
    { 2, 915304, 3304 },
    { 2, 902087, 3233 },
    { 3, 889155, 3164 },
    { 5, 876500, 3098 },
    { 6, 864109, 3032 },
    { 4, 851982, 2968 },
    { 1, 840109, 2907 },
    { 6, 828480, 2846 },
    { 1, 817093, 2788 },
    { 2, 805940, 2732 },
    { 5, 795011, 2676 },
    { 3, 784306, 2623 },
    { 6, 773812, 2570 },
    { 2, 763529, 2519 },
    { 2, 753453, 2471 },
    { 6, 743570, 2422 },
    { 5, 733882, 2375 },
    { 0, 724381, 2329 },
    { 3, 715065, 2284 },
    { 5, 705928, 2241 },
    { 5, 696963, 2198 },
    { 2, 688169, 2157 },
    { 9, 679542, 2117 },
    { 5, 671072, 2077 },
    { 6, 662766, 2040 },
    { 6, 654605, 2001 },
    { 6, 646599, 1965 },
    { 8, 638737, 1929 },
    { 8, 631018, 1894 },
    { 9, 623440, 1861 },
    { 1, 615994, 1827 },
    { 5, 608684, 1795 },
    { 6, 601501, 1763 },
    { 6, 594447, 1733 },
    { 7, 587514, 1703 },
    { 1, 580703, 1674 },
    { 4, 574008, 1644 },
    { 4, 567433, 1617 },
    { 2, 560963, 1589 },
    { 4, 554608, 1562 },
    { 9, 548359, 1536 },
    { 7, 542215, 1510 },
    { 7, 536174, 1485 },
    { 4, 530232, 1460 },
    { 1, 524389, 1436 },
    { 5, 518644, 1413 },
    { 7, 512991, 1390 },
    { 6, 507430, 1368 },
    { 6, 501960, 1346 },
    { 2, 496578, 1325 },
    { 6, 491280, 1303 },
    { 7, 486068, 1282 },
    { 7, 480937, 1262 },
    { 2, 475888, 1242 },
    { 7, 470918, 1223 },
    { 4, 466026, 1204 },
    { 5, 461208, 1185 },
    { 7, 456466, 1167 },
    { 3, 451796, 1149 },
    { 7, 447200, 1132 },
    { 6, 442671, 1115 },
    { 3, 438211, 1098 },
    { 4, 433818, 1082 },
    { 6, 429489, 1065 },
    { 5, 425226, 1049 },
    { 6, 421028, 1034 },
    { 4, 416889, 1019 },
    { 4, 412812, 1004 },
    { 9, 408794, 989 },
    { 8, 404835, 975 },
    { 4, 400933, 961 },
    { 4, 397087, 947 },
    { 7, 393297, 934 },
    { 3, 389559, 920 },
    { 4, 385878, 908 },
    { 8, 382245, 895 },
    { 7, 378663, 882 },
    { 7, 375133, 870 },
    { 2, 371652, 858 },
    { 8, 368218, 846 },
    { 2, 364832, 834 },
    { 8, 361493, 823 },
    { 8, 358200, 812 },
    { 6, 354951, 801 },
    { 4, 351746, 790 },
    { 7, 348586, 780 },
    { 2, 345465, 769 },
    { 2, 342387, 759 },
    { 6, 339351, 749 },
    { 4, 336355, 739 },
    { 8, 333399, 730 },
    { 10, 330480, 720 },
    { 7, 327599, 710 },
    { 9, 324756, 701 },
    { 1, 321951, 692 },
    { 4, 319182, 683 },
    { 1, 316447, 674 },
    { 3, 313749, 666 },
    { 7, 311084, 657 },
    { 9, 308454, 649 },
    { 10, 305857, 641 },
    { 3, 303292, 633 },
    { 6, 300759, 625 },
    { 3, 298258, 617 },
    { 2, 295788, 610 },
    { 8, 293348, 602 },
    { 6, 290939, 595 },
    { 9, 288558, 587 },
    { 10, 286211, 581 },
    { 7, 283886, 573 },
    { 5, 281592, 567 },
    { 6, 279325, 559 },
    { 8, 277087, 553 },
    { 5, 274876, 547 },
    { 6, 272689, 540 },
    { 1, 270529, 534 },
    { 6, 268395, 527 },
    { 2, 266285, 521 },
    { 2, 264201, 515 },
};

// value = m 2^e
struct Fixed {
    spv::Id m; // 64 bits, signed
    spv::Id e; // 32 bits
};

class DepthMath {
public:
    DepthMath(spv::Builder &b, spv::Id glsl)
        : b(b)
        , glsl(glsl)
        , i64(b.makeIntType(64))
        , i32(b.makeIntType(32))
        , u32(b.makeUintType(32))
        , boolean(b.makeBoolType()) {}

    spv::Builder &b;
    const spv::Id glsl;
    const spv::Id i64, i32, u32, boolean;

    spv::Id k64(int64_t value) { return b.makeInt64Constant(value); }
    spv::Id k32(int value) { return b.makeIntConstant(value); }
    spv::Id op(spv::Op code, spv::Id x, spv::Id y) { return b.createBinOp(code, b.getTypeId(x), x, y); }
    spv::Id add(spv::Id x, spv::Id y) { return op(spv::OpIAdd, x, y); }
    spv::Id sub(spv::Id x, spv::Id y) { return op(spv::OpISub, x, y); }
    spv::Id mul(spv::Id x, spv::Id y) { return op(spv::OpIMul, x, y); }
    spv::Id band(spv::Id x, spv::Id y) { return op(spv::OpBitwiseAnd, x, y); }
    spv::Id bor(spv::Id x, spv::Id y) { return op(spv::OpBitwiseOr, x, y); }
    spv::Id shl(spv::Id x, int count) { return count ? op(spv::OpShiftLeftLogical, x, k32(count)) : x; }
    // toward minus infinity
    spv::Id shr(spv::Id x, int count) { return count ? op(spv::OpShiftRightArithmetic, x, k32(count)) : x; }
    spv::Id cmp(spv::Op code, spv::Id x, spv::Id y) { return b.createBinOp(code, boolean, x, y); }
    spv::Id select(spv::Id condition, spv::Id x, spv::Id y) { return b.createTriOp(spv::OpSelect, b.getTypeId(x), condition, x, y); }
    spv::Id neg(spv::Id x) { return b.createUnaryOp(spv::OpSNegate, b.getTypeId(x), x); }
    spv::Id zero(spv::Id like) { return b.getTypeId(like) == i64 ? k64(0) : k32(0); }
    spv::Id negative(spv::Id x) { return cmp(spv::OpSLessThan, x, zero(x)); }
    spv::Id is_zero(spv::Id x) { return cmp(spv::OpIEqual, x, zero(x)); }
    spv::Id abs(spv::Id x) { return select(negative(x), neg(x), x); }
    spv::Id widen(spv::Id x) { return b.createUnaryOp(spv::OpSConvert, i64, x); }
    spv::Id narrow(spv::Id x) { return b.createUnaryOp(spv::OpSConvert, i32, x); }
    spv::Id smax(spv::Id x, spv::Id y) { return b.createBuiltinCall(i32, glsl, GLSLstd450SMax, { x, y }); }
    spv::Id smax64(spv::Id x, spv::Id y) { return select(cmp(spv::OpSGreaterThan, x, y), x, y); }
    spv::Id clamp(spv::Id x, int low, int high) { return b.createBuiltinCall(i32, glsl, GLSLstd450SClamp, { x, k32(low), k32(high) }); }

    // x 2^count, toward minus infinity: the count is a 32-bit integer of either sign
    spv::Id shift(spv::Id x, spv::Id count) {
        const spv::Id left = b.createBinOp(spv::OpShiftLeftLogical, i64, x, clamp(count, 0, 63));
        const spv::Id right = b.createBinOp(spv::OpShiftRightArithmetic, i64, x, clamp(neg(count), 0, 63));
        return select(negative(count), right, left);
    }

    // How many bits x >= 0 takes, as a 32-bit integer
    spv::Id bit_length(spv::Id x) {
        const auto top_bit = [&](spv::Id half) {
            const spv::Id word = b.createUnaryOp(spv::OpBitcast, u32, narrow(half));
            // -1 for 0
            return b.createUnaryOp(spv::OpBitcast, i32, b.createBuiltinCall(u32, glsl, GLSLstd450FindUMsb, { word }));
        };
        const spv::Id high = shr(x, 32);
        return select(is_zero(high), add(top_bit(x), k32(1)), add(top_bit(high), k32(33)));
    }

    // A float z >= 0, from its bits: a mantissa of 24 bits, or 0
    Fixed mantissa(spv::Id bits) {
        const spv::Id exponent = band(shr(bits, 23), k32(0xFF));
        const spv::Id fraction = widen(band(bits, k32(0x7FFFFF)));
        const spv::Id up = sub(k32(24), bit_length(fraction));
        const spv::Id denormal = is_zero(exponent);
        return { select(denormal, shift(fraction, up), bor(fraction, k64(0x800000))), select(denormal, sub(k32(-149), up), sub(exponent, k32(150))) };
    }

    // z (a mantissa of 24 bits, or 0) times n >= 0, which is cut to its 24 upper bits: 27 bits. The partial products
    // are cut under the 31st bit after the point of the product of the mantissas, 23 is added, and 26 of these bits are kept
    Fixed mul1(const Fixed &z, spv::Id n) {
        const spv::Id bits = bit_length(n);
        const spv::Id multiplier = shift(n, sub(k32(24), bits));
        spv::Id sum = add(k64(23), mul(z.m, shr(multiplier, 15)));
        for (int j = 9; j < 24; j++)
            sum = add(sum, band(neg(band(shr(multiplier, 23 - j), k64(1))), shr(z.m, j - 8)));
        const spv::Id product = shr(sum, 5);
        // 28 bits when the mantissas give 2 or more: its last bit is dropped
        const spv::Id carry = cmp(spv::OpSGreaterThanEqual, product, k64(1 << 27));
        return { select(carry, shr(product, 1), product), add(add(z.e, sub(bits, k32(24))), select(carry, k32(21), k32(20))) };
    }

    // x + y as an adder of floats with mantissas of that many bits does it: the smaller one is cut at the last bit of
    // the larger one, or one bit under it for a difference, and the result is cut to these bits
    Fixed sum(const Fixed &x, const Fixed &y, int bits = 28) {
        const spv::Id abs_x = abs(x.m), abs_y = abs(y.m);
        const spv::Id lead_x = add(bit_length(abs_x), x.e), lead_y = add(bit_length(abs_y), y.e);
        const spv::Id swap = cmp(spv::OpSGreaterThan, lead_y, lead_x);
        const spv::Id large = select(swap, abs_y, abs_x), small = select(swap, abs_x, abs_y);
        const spv::Id large_e = select(swap, y.e, x.e), small_e = select(swap, x.e, y.e);
        const spv::Id same_sign = b.createBinOp(spv::OpLogicalEqual, boolean, negative(x.m), negative(y.m));
        const spv::Id unit = sub(select(swap, lead_y, lead_x), select(same_sign, k32(bits), k32(bits + 1)));
        const spv::Id large_units = shift(large, sub(large_e, unit));
        const spv::Id small_units = shift(small, sub(small_e, unit));
        const spv::Id total = select(same_sign, add(large_units, small_units), sub(large_units, small_units));
        // the smaller one can still be the larger number, when both have the same leading bit
        const spv::Id minus = b.createBinOp(spv::OpLogicalNotEqual, boolean, negative(select(swap, y.m, x.m)), negative(total));
        const spv::Id extra = smax(sub(bit_length(abs(total)), k32(bits)), k32(0));
        const spv::Id kept = b.createBinOp(spv::OpShiftRightArithmetic, i64, abs(total), extra);
        const spv::Id zero_x = is_zero(x.m), zero_y = is_zero(y.m);
        return { select(zero_x, y.m, select(zero_y, x.m, select(minus, neg(kept), kept))), select(zero_x, y.e, select(zero_y, x.e, add(unit, extra))) };
    }

    // s >= 0, cut to its 28 upper bits, times the reciprocal (25 bits): 27 or 28 bits. The partial products are cut
    // under the 30th bit after the point, 10 is added, and 26 of these bits are kept
    Fixed mul2(const Fixed &s, const Fixed &reciprocal) {
        const spv::Id bits = bit_length(s.m);
        const spv::Id multiplicand = shift(s.m, sub(k32(28), bits));
        spv::Id sum = add(k64(10), mul(multiplicand, shr(reciprocal.m, 21)));
        for (int j = 4; j < 25; j++)
            sum = add(sum, band(neg(band(shr(reciprocal.m, 24 - j), k64(1))), shr(multiplicand, j - 3)));
        return { shr(sum, 4), add(add(s.e, sub(bits, k32(28))), add(reciprocal.e, k32(25))) };
    }

    // p >= 0 to 24 bits: half of the last bit kept and one unit of the last bit of p round up
    Fixed round(const Fixed &p) {
        const spv::Id extra = sub(bit_length(p.m), k32(24));
        const spv::Id cut = smax(extra, k32(1));
        const spv::Id half = b.createBinOp(spv::OpShiftLeftLogical, i64, k64(1), sub(cut, k32(1)));
        const spv::Id rounded = b.createBinOp(spv::OpShiftRightArithmetic, i64, add(add(p.m, half), k64(1)), cut);
        const spv::Id long_enough = cmp(spv::OpSGreaterThan, extra, k32(0));
        return { select(long_enough, rounded, p.m), select(long_enough, add(p.e, extra), p.e) };
    }

    // (z_0 w_0 + z_1 w_1 + z_2 w_2) times the reciprocal, to 24 bits
    Fixed weighted(const std::array<Fixed, 3> &z, const std::array<spv::Id, 3> &w, const Fixed &reciprocal) {
        Fixed total{};
        for (int i = 0; i < 3; i++) {
            Fixed term = mul1(z[i], abs(w[i]));
            term.m = select(negative(w[i]), neg(term.m), term.m);
            total = i == 0 ? term : sum(total, term);
        }
        const Fixed result = round(mul2({ abs(total.m), total.e }, reciprocal));
        return { select(negative(total.m), neg(result.m), result.m), result.e };
    }

    // 1 / area for area > 0: 25 bits
    Fixed reciprocal(spv::Id area) {
        const spv::Id iv3 = b.makeVectorType(i32, 3);
        const spv::Id table_type = b.makeArrayType(iv3, b.makeUintConstant(128), 0);
        std::vector<spv::Id> rows;
        for (const auto &segment : RECIPROCAL_SEGMENTS)
            rows.push_back(b.makeCompositeConstant(iv3, { k32(segment[0]), k32(segment[1]), k32(segment[2]) }));
        const spv::Id table = b.createVariable(spv::NoPrecision, spv::StorageClassPrivate, table_type, "vita_reciprocal_segments", b.makeCompositeConstant(table_type, rows));

        const spv::Id bits = bit_length(area);
        const spv::Id d = shift(area, sub(k32(24), bits));
        const spv::Id segment = clamp(narrow(shr(d, 16)), 128, 255);
        const spv::Id x = band(d, k64(0xFFFF));
        // read once, into a variable: the GLSL made of this would index the table again for every use of the row
        // otherwise, which the compiler of a driver takes long over
        const spv::Id row_once = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, iv3, "vita_reciprocal_segment");
        b.createStore(b.createLoad(usse::utils::create_access_chain(b, spv::StorageClassPrivate, table, { sub(segment, k32(128)) }), spv::NoPrecision), row_once);
        const spv::Id row = b.createLoad(row_once, spv::NoPrecision);
        const auto coefficient = [&](int index) { return widen(b.createCompositeExtract(row, i32, index)); };
        const spv::Id base = b.createBinOp(spv::OpSDiv, i64, k64(int64_t{ 1 } << 32), widen(segment));
        const spv::Id curve = add(sub(shl(coefficient(0), 30), shl(mul(coefficient(1), x), 15)), mul(coefficient(2), mul(x, x)));
        // the reciprocal of a power of two is exact
        const spv::Id power = cmp(spv::OpIEqual, d, k64(1 << 23));
        return { select(power, k64(1 << 24), add(base, shr(curve, 33))), sub(select(power, k32(-23), k32(-24)), bits) };
    }
};

} // namespace

std::array<spv::Id, 3> create_vita_depth_setup(spv::Builder &b, spv::Id glsl, const std::array<spv::Id, 3> &positions, const std::array<spv::Id, 3> &depths, spv::Id bias) {
    DepthMath m(b, glsl);
    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id iv4 = b.makeVectorType(m.i32, 4);
    const auto both = [&](spv::Id x, spv::Id y) { return b.createBinOp(spv::OpLogicalAnd, m.boolean, x, y); };

    // The units of the depth bias move the depth of each corner by as many steps of its own last bit, cut to a float.
    // 0 takes the steps of 1
    const spv::Id units = m.shr(m.shl(bias, 22), 27);
    const spv::Id from_zero = b.createUnaryOp(spv::OpBitcast, m.i32, b.createBinOp(spv::OpFMul, f32, b.createUnaryOp(spv::OpConvertSToF, f32, m.smax(units, m.k32(0))), b.makeFloatConstant(1.0f / 8388608.0f)));
    const auto moved_by_units = [&](spv::Id bits) {
        const spv::Id moved = m.add(bits, units);
        const spv::Id exponent = m.shr(bits, 23), moved_exponent = m.shr(moved, 23);
        const spv::Id fraction = m.band(moved, m.k32(0x7FFFFF));
        // the steps past the next power of two are twice as large, and those under this one half as large
        const spv::Id above = m.bor(m.band(moved, m.k32(~0x7FFFFF)), m.shr(fraction, 1));
        const spv::Id below = m.sub(moved, m.sub(m.k32(0x800000), fraction));
        const spv::Id result = m.select(m.cmp(spv::OpSGreaterThan, moved_exponent, exponent), above, m.select(m.cmp(spv::OpSLessThan, moved_exponent, exponent), below, moved));
        return m.select(m.is_zero(bits), from_zero, m.smax(result, m.k32(0)));
    };

    // the corners in 16ths of a pixel. Only a triangle in front of the eye and near the surface is computed
    spv::Id valid = b.makeBoolConstant(true);
    std::array<spv::Id, 3> x, y, depth_bits;
    std::array<Fixed, 3> z;
    const spv::Id limit = b.makeFloatConstant(16384.0f);
    for (int i = 0; i < 3; i++) {
        const auto sixteenths = [&](int component) {
            const spv::Id pixels = b.createCompositeExtract(positions[i], f32, component);
            valid = both(valid, b.createBinOp(spv::OpFOrdLessThan, m.boolean, b.createBuiltinCall(f32, glsl, GLSLstd450FAbs, { pixels }), limit));
            const spv::Id clamped = b.createBuiltinCall(f32, glsl, GLSLstd450FClamp, { pixels, b.makeFloatConstant(-16384.0f), limit });
            const spv::Id rounded = b.createBuiltinCall(f32, glsl, GLSLstd450Round, { b.createBinOp(spv::OpFMul, f32, clamped, b.makeFloatConstant(16.0f)) });
            return m.widen(b.createUnaryOp(spv::OpConvertFToS, m.i32, rounded));
        };
        x[i] = sixteenths(0);
        y[i] = sixteenths(1);
        valid = both(valid, b.createBinOp(spv::OpFOrdGreaterThan, m.boolean, b.createCompositeExtract(positions[i], f32, 2), b.makeFloatConstant(0.0f)));
        depth_bits[i] = b.createUnaryOp(spv::OpBitcast, m.i32, depths[i]);
        // -0 is 0
        depth_bits[i] = m.select(m.cmp(spv::OpIEqual, depth_bits[i], m.k32(INT32_MIN)), m.k32(0), depth_bits[i]);
        // neither negative, infinite nor a NaN
        valid = both(valid, m.cmp(spv::OpSGreaterThanEqual, depth_bits[i], m.k32(0)));
        valid = both(valid, m.cmp(spv::OpSLessThan, depth_bits[i], m.k32(0x7F800000)));
        depth_bits[i] = m.select(m.negative(depth_bits[i]), depth_bits[i], moved_by_units(depth_bits[i]));
    }

    // The Vita adds the terms of the corners from the top one down, and from the left one among those of a row
    const auto exchange = [&](int first, int second) {
        const spv::Id same_row = m.cmp(spv::OpIEqual, y[second], y[first]);
        const spv::Id before = b.createBinOp(spv::OpLogicalOr, m.boolean, m.cmp(spv::OpSLessThan, y[second], y[first]), both(same_row, m.cmp(spv::OpSLessThan, x[second], x[first])));
        for (auto *values : { &x, &y, &depth_bits }) {
            const spv::Id upper = m.select(before, (*values)[second], (*values)[first]);
            (*values)[second] = m.select(before, (*values)[first], (*values)[second]);
            (*values)[first] = upper;
        }
    };
    exchange(0, 1);
    exchange(1, 2);
    exchange(0, 1);
    for (int i = 0; i < 3; i++)
        z[i] = m.mantissa(depth_bits[i]);

    const spv::Id area = m.sub(m.mul(m.sub(x[1], x[0]), m.sub(y[2], y[0])), m.mul(m.sub(x[2], x[0]), m.sub(y[1], y[0])));
    valid = both(valid, m.cmp(spv::OpINotEqual, area, m.k64(0)));
    const spv::Id flipped = m.negative(area);
    const Fixed reciprocal = m.reciprocal(m.abs(area));

    // the steps of the edge functions across and down a pixel
    std::array<spv::Id, 3> across, down;
    for (int i = 0; i < 3; i++) {
        const int next = (i + 1) % 3, last = (i + 2) % 3;
        const spv::Id step_x = m.shl(m.sub(y[next], y[last]), 4);
        const spv::Id step_y = m.shl(m.sub(x[last], x[next]), 4);
        across[i] = m.select(flipped, m.neg(step_x), step_x);
        down[i] = m.select(flipped, m.neg(step_y), step_y);
    }
    const Fixed slope_x = m.weighted(z, across, reciprocal);
    const Fixed slope_y = m.weighted(z, down, reciprocal);

    // The fragment shader has three vectors left among its inputs. The reciprocal is 25 bits, the factor of the depth
    // bias is the 5 bits above it, and bit 30 tells that the triangle is computed. The coordinates are 20 bits each: the low 12 bits of those of the second corner are
    // above those of the first one, and their 8 high bits above those of the third one
    const auto low20 = [&](spv::Id value) { return m.band(m.narrow(value), m.k32(0xFFFFF)); };
    const auto packed = [&](spv::Id low, spv::Id high) { return m.bor(low20(low), m.shl(m.narrow(high), 20)); };
    return {
        b.createCompositeConstruct(iv4, { depth_bits[0], depth_bits[1], depth_bits[2], m.bor(m.bor(m.narrow(reciprocal.m), m.shl(m.band(bias, m.k32(31)), 25)), m.select(valid, m.k32(1 << 30), m.k32(0))) }),
        b.createCompositeConstruct(iv4, { m.narrow(slope_x.m), slope_x.e, m.narrow(slope_y.m), slope_y.e }),
        b.createCompositeConstruct(iv4, { packed(x[0], x[1]), packed(y[0], y[1]), packed(x[2], m.shr(x[1], 12)), packed(y[2], m.shr(y[1], 12)) }),
    };
}

spv::Id create_vita_depth(spv::Builder &b, spv::Id glsl, const std::array<spv::Id, 3> &setup, spv::Id pixel, spv::Id &valid) {
    DepthMath m(b, glsl);
    const auto field = [&](int vector, int component) { return b.createCompositeExtract(setup[vector], m.i32, component); };

    valid = m.cmp(spv::OpINotEqual, m.band(field(0, 3), m.k32(1 << 30)), m.k32(0));
    const std::array<Fixed, 3> z{ m.mantissa(field(0, 0)), m.mantissa(field(0, 1)), m.mantissa(field(0, 2)) };
    // the coordinates as create_vita_depth_setup packed them
    const auto first = [&](int component) { return m.widen(m.shr(m.shl(field(2, component), 12), 12)); };
    const auto second = [&](int low, int high) {
        const spv::Id low_bits = m.band(b.createBinOp(spv::OpShiftRightLogical, m.i32, field(2, low), m.k32(20)), m.k32(0xFFF));
        return m.widen(m.bor(low_bits, m.shl(m.shr(m.shl(field(2, high), 4), 24), 12)));
    };
    const std::array<spv::Id, 3> x{ first(0), second(0, 2), first(2) };
    const std::array<spv::Id, 3> y{ first(1), second(1, 3), first(3) };
    // twice the area: its sign is the facing, and its length gives the exponent of the reciprocal, which is exact
    // for a power of two
    const spv::Id area = m.sub(m.mul(m.sub(x[1], x[0]), m.sub(y[2], y[0])), m.mul(m.sub(x[2], x[0]), m.sub(y[1], y[0])));
    const spv::Id flipped = m.negative(area);
    const spv::Id reciprocal_bits = m.band(field(0, 3), m.k32((1 << 25) - 1));
    const spv::Id power = m.cmp(spv::OpIEqual, reciprocal_bits, m.k32(1 << 24));
    const Fixed reciprocal{ m.widen(reciprocal_bits), m.sub(m.select(power, m.k32(-23), m.k32(-24)), m.bit_length(m.abs(area))) };

    // the edge functions at the top left corner of the tile
    const spv::Id pixel_x = b.createCompositeExtract(pixel, m.i32, 0), pixel_y = b.createCompositeExtract(pixel, m.i32, 1);
    const spv::Id tile_x = m.shl(m.widen(m.band(pixel_x, m.k32(~31))), 4), tile_y = m.shl(m.widen(m.band(pixel_y, m.k32(~31))), 4);
    std::array<spv::Id, 3> w;
    for (int i = 0; i < 3; i++) {
        const int next = (i + 1) % 3, last = (i + 2) % 3;
        const spv::Id edge = m.sub(m.mul(m.sub(x[next], tile_x), m.sub(y[last], tile_y)), m.mul(m.sub(x[last], tile_x), m.sub(y[next], tile_y)));
        w[i] = m.select(flipped, m.neg(edge), edge);
    }
    const Fixed slope_x{ m.widen(field(1, 0)), field(1, 1) }, slope_y{ m.widen(field(1, 2)), field(1, 3) };
    // The factor of the depth bias times the slope, which is the sum of the slopes across and down, moves the value at
    // the corner of the tile, as an adder of floats of 24 bits does it. Nothing goes under 0
    const spv::Id factor = m.shr(m.shl(field(0, 3), 2), 27);
    const Fixed steepness = m.sum({ m.abs(slope_x.m), slope_x.e }, { m.abs(slope_y.m), slope_y.e });
    Fixed corner = m.sum(m.weighted(z, w, reciprocal), { m.mul(steepness.m, m.widen(factor)), steepness.e }, 24);
    corner.m = m.select(m.negative(corner.m), m.k64(0), corner.m);

    // The unit of the sum is a 1024th of the last bit of the value at the corner, which has the slopes of half a
    // pixel cut to 512ths of that bit. Slopes too steep for it, next to a corner at 0, take a coarser unit.
    const spv::Id fine_unit = m.sub(m.select(m.is_zero(corner.m), m.k32(-4096), corner.e), m.k32(10));
    const auto lead = [&](const Fixed &slope) { return m.select(m.is_zero(slope.m), m.k32(-8192), m.add(m.bit_length(m.abs(slope.m)), slope.e)); };
    const spv::Id unit = m.smax(fine_unit, m.sub(m.smax(lead(slope_x), lead(slope_y)), m.k32(46)));
    const spv::Id corner_size = m.shift(m.shl(m.abs(corner.m), 10), m.sub(fine_unit, unit));
    const spv::Id corner_units = m.select(m.negative(corner.m), m.neg(corner_size), corner_size);
    const auto half_pixels = [&](const Fixed &slope, spv::Id coordinate) {
        const spv::Id steps = m.add(m.shl(m.band(coordinate, m.k32(31)), 1), m.k32(1));
        // cut down, but a slope under one unit is none
        const spv::Id count = m.sub(m.sub(slope.e, m.k32(1)), unit);
        const spv::Id cut = m.select(m.is_zero(m.shift(m.abs(slope.m), count)), m.k64(0), m.shift(slope.m, count));
        return m.mul(cut, m.widen(steps));
    };
    const spv::Id total = m.add(corner_units, m.add(half_pixels(slope_x, pixel_x), half_pixels(slope_y, pixel_y)));

    // cut to a float, toward zero
    const spv::Id positive = m.cmp(spv::OpSGreaterThan, total, m.k64(0));
    const spv::Id extra = m.sub(m.bit_length(m.select(positive, total, m.k64(0))), m.k32(24));
    const spv::Id fraction = m.band(m.narrow(m.shift(total, m.neg(extra))), m.k32(0x7FFFFF));
    const spv::Id exponent = m.add(m.add(unit, extra), m.k32(150));
    spv::Id bits = m.bor(m.shl(m.clamp(exponent, 0, 254), 23), fraction);
    bits = m.select(m.cmp(spv::OpSGreaterThan, exponent, m.k32(254)), m.k32(0x7F7FFFFF), bits);
    bits = m.select(b.createBinOp(spv::OpLogicalAnd, m.boolean, positive, m.cmp(spv::OpSGreaterThan, exponent, m.k32(0))), bits, m.k32(0));
    // a triangle of one depth has exactly that depth
    const spv::Id flat = b.createBinOp(spv::OpLogicalAnd, m.boolean, m.cmp(spv::OpIEqual, field(0, 0), field(0, 1)), m.cmp(spv::OpIEqual, field(0, 1), field(0, 2)));
    bits = m.select(flat, field(0, 0), bits);
    return b.createUnaryOp(spv::OpBitcast, b.makeFloatType(32), bits);
}

namespace {

// The reciprocal of the area which a Vita uses for the inputs of a fragment program (21 bits), measured on one for
// 33524 areas: the arithmetic of create_vita_tile_setup gives every one of them. A Vita rounds the area to 21 bits
// first (a half goes up). The reciprocal is then a curve of the second degree in each of the 64 ranges of the 6 bits
// under the leading one, taken from the middle of the range. For each range: the value at its middle in 64ths, the
// slope there in halves and the curvature.
constexpr int32_t INPUT_RECIPROCAL_CURVES[64][3] = {
    { 133177312, 64526, 500 },
    { 131144064, 62571, 477 },
    { 129171968, 60703, 456 },
    { 127258320, 58918, 436 },
    { 125400528, 57210, 417 },
    { 123596208, 55575, 399 },
    { 121843072, 54010, 383 },
    { 120138976, 52510, 367 },
    { 118481888, 51071, 352 },
    { 116869888, 49691, 338 },
    { 115301152, 48366, 324 },
    { 113774000, 47093, 311 },
    { 112286752, 45870, 299 },
    { 110837888, 44694, 288 },
    { 109425936, 43562, 277 },
    { 108049520, 42473, 267 },
    { 106707280, 41424, 257 },
    { 105398000, 40414, 247 },
    { 104120448, 39440, 239 },
    { 102873488, 38501, 230 },
    { 101656048, 37595, 222 },
    { 100467088, 36721, 214 },
    { 99305632, 35877, 207 },
    { 98170704, 35061, 200 },
    { 97061424, 34273, 193 },
    { 95976944, 33512, 187 },
    { 94916432, 32775, 181 },
    { 93879088, 32063, 175 },
    { 92864176, 31373, 169 },
    { 91870976, 30706, 164 },
    { 90898800, 30059, 159 },
    { 89946976, 29433, 154 },
    { 89014896, 28826, 149 },
    { 88101920, 28238, 144 },
    { 87207488, 27667, 140 },
    { 86331024, 27114, 136 },
    { 85472016, 26577, 132 },
    { 84629920, 26056, 128 },
    { 83804256, 25550, 124 },
    { 82994560, 25059, 121 },
    { 82200352, 24581, 117 },
    { 81421200, 24118, 114 },
    { 80656688, 23667, 111 },
    { 79906400, 23228, 108 },
    { 79169936, 22802, 105 },
    { 78446912, 22388, 102 },
    { 77736992, 21984, 99 },
    { 77039792, 21592, 96 },
    { 76354992, 21210, 94 },
    { 75682272, 20837, 91 },
    { 75021280, 20475, 89 },
    { 74371760, 20122, 87 },
    { 73733376, 19778, 84 },
    { 73105856, 19443, 82 },
    { 72488928, 19116, 80 },
    { 71882320, 18797, 78 },
    { 71285792, 18487, 76 },
    { 70699072, 18184, 74 },
    { 70121936, 17888, 73 },
    { 69554144, 17599, 71 },
    { 68995488, 17318, 69 },
    { 68445712, 17043, 67 },
    { 67904640, 16775, 66 },
    { 67372064, 16512, 64 },
};

} // namespace

VitaTileSetup create_vita_tile_setup(spv::Builder &b, spv::Id glsl, const std::array<spv::Id, 3> &x, const std::array<spv::Id, 3> &y) {
    DepthMath m(b, glsl);
    std::array<spv::Id, 3> wide_x, wide_y;
    for (int i = 0; i < 3; i++) {
        wide_x[i] = m.widen(x[i]);
        wide_y[i] = m.widen(y[i]);
    }
    const spv::Id area = m.sub(m.mul(m.sub(wide_x[1], wide_x[0]), m.sub(wide_y[2], wide_y[0])), m.mul(m.sub(wide_x[2], wide_x[0]), m.sub(wide_y[1], wide_y[0])));
    const spv::Id flipped = m.negative(area);

    VitaTileSetup setup;
    for (int i = 0; i < 3; i++) {
        const int j = (i + 1) % 3, k = (i + 2) % 3;
        const spv::Id weight = m.sub(m.mul(wide_x[j], wide_y[k]), m.mul(wide_x[k], wide_y[j]));
        setup.weights[i] = m.select(flipped, m.neg(weight), weight);
        // what a 16th of a pixel across and down takes from it
        const spv::Id across = m.sub(wide_y[j], wide_y[k]), down = m.sub(wide_x[k], wide_x[j]);
        setup.across[i] = m.select(flipped, m.neg(across), across);
        setup.down[i] = m.select(flipped, m.neg(down), down);
    }

    const spv::Id row_type = b.makeVectorType(m.i32, 3);
    const spv::Id table_type = b.makeArrayType(row_type, b.makeUintConstant(64), 0);
    std::vector<spv::Id> rows;
    for (const auto &curve : INPUT_RECIPROCAL_CURVES)
        rows.push_back(b.makeCompositeConstant(row_type, { m.k32(curve[0]), m.k32(curve[1]), m.k32(curve[2]) }));
    const spv::Id table = b.createVariable(spv::NoPrecision, spv::StorageClassPrivate, table_type, "vita_input_reciprocal_curves", b.makeCompositeConstant(table_type, rows));

    // the area as 21 bits, rounded: 2^20 to 2^21 (2^21 is the end of the last range)
    const spv::Id bits = m.bit_length(m.abs(area));
    const spv::Id whole = m.smax64(m.shift(m.abs(area), m.sub(m.k32(24), bits)), m.k64(1 << 23));
    const spv::Id d = m.shr(m.add(whole, m.k64(4)), 3);
    const spv::Id segment = m.clamp(m.narrow(m.shr(d, 14)), 64, 127);
    // read once, into a variable (see the reciprocal of the area)
    const spv::Id row_once = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, row_type, "vita_input_reciprocal_curve");
    b.createStore(b.createLoad(usse::utils::create_access_chain(b, spv::StorageClassPrivate, table, { m.sub(segment, m.k32(64)) }), spv::NoPrecision), row_once);
    const spv::Id row = b.createLoad(row_once, spv::NoPrecision);
    // The curve, like the one of create_vita_perspective_division: both products are sums of rows, one for each Booth
    // digit (-2 to 2, from 3 bits) of one of their factors, which is the size of the digit times the other factor,
    // rounded where it is cut, then given the sign of the digit
    const auto add_row = [&](spv::Id sum, spv::Id digit, spv::Id factor, int64_t round, int cut) {
        const spv::Id low = m.band(digit, m.k64(1));
        const spv::Id middle = m.band(m.shr(digit, 1), m.k64(1));
        const spv::Id negative = m.band(m.shr(digit, 2), m.k64(1));
        const spv::Id one = m.op(spv::OpBitwiseXor, low, middle);
        const spv::Id two = m.band(m.op(spv::OpBitwiseXor, middle, negative), m.op(spv::OpBitwiseXor, one, m.k64(1)));
        const spv::Id size = m.add(one, m.shl(two, 1));
        const spv::Id row_value = m.shr(m.add(m.mul(size, factor), m.k64(round)), cut);
        return m.add(sum, m.select(m.cmp(spv::OpINotEqual, negative, m.k64(0)), m.neg(row_value), row_value));
    };
    // e: the 14 bits under the range, from its middle
    const spv::Id e = m.sub(m.sub(d, m.shl(m.widen(segment), 14)), m.k64(8192));
    // The slope times e, in 16ths: the 14 bits of e make 7 digits. A row is rounded to the nearest 16th, half of one
    // down
    const spv::Id slope = m.widen(b.createCompositeExtract(row, m.i32, 1));
    const spv::Id e_digits = m.band(m.shl(e, 1), m.k64(0x7FFF));
    spv::Id linear = m.k64(0);
    for (int i = 0; i < 7; i++)
        linear = add_row(linear, m.band(m.shr(e_digits, 2 * i), m.k64(7)), m.shl(slope, 2 * i), 1023, 11);
    // The square of e without its lowest bit, cut of 13 bits. The squarer leaves out the partial products of bits 2
    // and 3 with each other and adds 173 (172 to 174 give the same for all the areas measured)
    const spv::Id halved = m.shr(e, 1);
    const spv::Id left_out = m.band(halved, m.k64(12));
    const spv::Id square = m.shr(m.sub(m.add(m.mul(halved, halved), m.k64(173)), m.mul(left_out, left_out)), 13);
    // The curvature times the square, in 64ths: the 5 digits are those of the curvature. A row is rounded to the
    // nearest 64th, half of one up
    const spv::Id curvature_digits = m.shl(m.widen(b.createCompositeExtract(row, m.i32, 2)), 1);
    spv::Id quadratic = m.k64(0);
    for (int i = 0; i < 5; i++)
        quadratic = add_row(quadratic, m.band(m.shr(curvature_digits, 2 * i), m.k64(7)), m.shl(square, 2 * i), 64, 7);
    spv::Id curve = m.shr(m.sub(m.add(m.widen(b.createCompositeExtract(row, m.i32, 0)), quadratic), m.shl(linear, 2)), 6);
    // an area that rounds up to the next power of two has the reciprocal of one, which is exact
    curve = m.select(m.cmp(spv::OpIEqual, d, m.k64(1 << 21)), m.k64(1 << 20), curve);
    // the reciprocal of a power of two is exact
    const spv::Id power = m.cmp(spv::OpIEqual, d, m.k64(1 << 20));
    setup.reciprocal = m.select(power, m.k64(1 << 23), m.shl(curve, 3));
    setup.reciprocal_exponent = m.sub(m.select(power, m.k32(-22), m.k32(-23)), bits);
    setup.valid = m.cmp(spv::OpINotEqual, area, m.k64(0));
    // 24 bits times a weight has to fit in 64 bits
    for (int i = 0; i < 3; i++)
        setup.valid = b.createBinOp(spv::OpLogicalAnd, m.boolean, setup.valid, m.cmp(spv::OpSLessThan, m.abs(setup.weights[i]), m.k64(int64_t{ 1 } << 34)));
    return setup;
}

namespace {

// The product of two mantissas of 24 bits as the multiplier of the Vita gives it, in units of 2^18: it adds the
// partial products of 2^18 and over, counts those of 2^17 as 2^18 for all it leaves out, and adds 2^22. Measured on
// 2569 single products, which an exact product does not give with any constant
spv::Id tile_product(DepthMath &m, spv::Id wide_x, spv::Id wide_y) {
    // under 2^31: 32 bits hold it
    const spv::Id x = m.narrow(wide_x), y = m.narrow(wide_y);
    spv::Id total = m.add(m.mul(m.shr(x, 18), y), m.k32(16));
    for (int k = 0; k < 18; k++)
        total = m.add(total, m.mul(m.band(m.shr(x, k), m.k32(1)), m.shr(m.add(y, m.k32(1 << (17 - k))), 18 - k)));
    return m.widen(total);
}

} // namespace

// With perspective, a Vita does not interpolate input / w from its values at the corners: each weight is multiplied by
// 1 / w of its corner first, cut to 24 bits, and the input is multiplied by that. Measured on two polygons of
// render_clip_planes drawn with a float as the input, one color channel at a time, and read to 23 bits at every pixel
// (120000 pixels): every pixel is that of a Vita so, where input / w rounded to a float before the weights has 15% of
// the tiles one unit of the 24 bits off, and a slope that sits on a half goes the other way.
VitaTileWeights create_vita_tile_weights(spv::Builder &b, spv::Id glsl, const VitaTileSetup &setup, const std::array<spv::Id, 3> *over_w) {
    DepthMath m(b, glsl);
    VitaTileWeights weights;
    const std::array<const std::array<spv::Id, 3> *, 3> sets{ &setup.weights, &setup.across, &setup.down };
    for (int i = 0; i < 3; i++) {
        spv::Id w_mantissa = spv::NoResult, w_exponent = spv::NoResult;
        if (over_w) {
            const spv::Id w_bits = b.createUnaryOp(spv::OpBitcast, m.i32, (*over_w)[i]);
            w_mantissa = m.widen(m.bor(m.band(w_bits, m.k32(0x7FFFFF)), m.k32(0x800000)));
            w_exponent = m.sub(m.band(m.shr(w_bits, 23), m.k32(0xFF)), m.k32(127));
        }
        for (int set = 0; set < 3; set++) {
            // the Vita holds a weight as 24 bits: what is under them is cut off
            const spv::Id weight = (*sets[set])[i];
            const spv::Id whole = m.abs(weight);
            const spv::Id weight_bits = m.bit_length(whole);
            weights.none[set][i] = m.is_zero(whole);
            weights.negative[set][i] = m.negative(weight);
            weights.bits[set][i] = m.shift(whole, m.sub(m.k32(24), weight_bits));
            weights.exponent[set][i] = m.sub(weight_bits, m.k32(1));
            if (over_w) {
                // for the steps, the exact product and the mean of what the multiplier leaves out: the 16 bits of a slope do not show it
                const spv::Id product = set == 0 ? tile_product(m, w_mantissa, weights.bits[set][i]) : m.shr(m.add(m.mul(w_mantissa, weights.bits[set][i]), m.k64(0x438000)), 18);
                const spv::Id carry = m.cmp(spv::OpSGreaterThanEqual, product, m.k64(1 << 29));
                weights.bits[set][i] = m.select(carry, m.shr(product, 6), m.shr(product, 5));
                weights.exponent[set][i] = m.add(m.add(weights.exponent[set][i], w_exponent), m.select(carry, m.k32(1), m.k32(0)));
            }
        }
    }
    return weights;
}

VitaTileWeights select_vita_tile_weights(spv::Builder &b, spv::Id condition, const VitaTileWeights &x, const VitaTileWeights &y) {
    VitaTileWeights weights = x;
    for (int set = 0; set < 3; set++) {
        for (int i = 0; i < 3; i++) {
            weights.bits[set][i] = b.createTriOp(spv::OpSelect, b.getTypeId(x.bits[set][i]), condition, x.bits[set][i], y.bits[set][i]);
            weights.exponent[set][i] = b.createTriOp(spv::OpSelect, b.getTypeId(x.exponent[set][i]), condition, x.exponent[set][i], y.exponent[set][i]);
        }
    }
    return weights;
}

spv::Id create_vita_tile_value(spv::Builder &b, spv::Id glsl, const VitaTileSetup &setup, const VitaTileWeights &weights, const std::array<spv::Id, 3> &values, spv::Id dx, spv::Id dy, spv::Id &valid) {
    DepthMath m(b, glsl);
    const spv::Id f32 = b.makeFloatType(32);
    const auto both = [&](spv::Id p, spv::Id q) { return b.createBinOp(spv::OpLogicalAnd, m.boolean, p, q); };
    valid = setup.valid;
    const auto product_of = [&](spv::Id x, spv::Id y) { return tile_product(m, x, y); };

    std::array<spv::Id, 3> mantissa, exponent, none, negative;
    for (int i = 0; i < 3; i++) {
        const spv::Id bits = b.createUnaryOp(spv::OpBitcast, m.i32, values[i]);
        const spv::Id biased = m.band(m.shr(bits, 23), m.k32(0xFF));
        mantissa[i] = m.widen(m.bor(m.band(bits, m.k32(0x7FFFFF)), m.k32(0x800000)));
        exponent[i] = m.sub(biased, m.k32(127));
        none[i] = m.is_zero(biased);
        negative[i] = m.negative(bits);
        valid = both(valid, m.cmp(spv::OpINotEqual, biased, m.k32(0xFF)));
    }

    // The sum of the values times three weights, times the reciprocal of the area, as the Vita computes it: 24 bits
    // (0 for none) times 2^exponent, and its sign
    struct Weighted {
        spv::Id bits, exponent, negative;
    };
    // For the slopes the product with the reciprocal is the exact one plus the mean of what the multiplier leaves out
    // instead: they are rounded to 16 bits, where this does not show, and with that multiplier for the slopes as well
    // AMD's Vulkan driver (RX 9070 XT) draws blocks of wrong pixels. The products with the weights have to be the
    // ones of a Vita for the slopes too: a slope that is a unit off moves a color by a step at the far side of a tile
    const auto weighted = [&](int set, bool as_measured) {
        // each product, of the mantissa of the value and of the weight
        std::array<spv::Id, 3> product, field, minus;
        for (int i = 0; i < 3; i++) {
            const spv::Id skipped = b.createBinOp(spv::OpLogicalOr, m.boolean, none[i], weights.none[set][i]);
            const spv::Id weight = weights.bits[set][i];
            product[i] = m.select(skipped, m.k64(0), product_of(mantissa[i], weight));
            field[i] = m.select(skipped, m.k32(-100000), m.add(exponent[i], weights.exponent[set][i]));
            minus[i] = b.createBinOp(spv::OpLogicalNotEqual, m.boolean, negative[i], weights.negative[set][i]);
        }
        // they are cut 27 bits under the leading bit of the largest one, and added
        const spv::Id largest = m.smax(m.smax(field[0], field[1]), field[2]);
        spv::Id total = m.k64(0);
        for (int i = 0; i < 3; i++) {
            const spv::Id term = m.shift(product[i], m.sub(m.sub(field[i], largest), m.k32(1)));
            total = m.add(total, m.select(minus[i], m.neg(term), term));
        }
        // the sum, cut to 24 bits, times the reciprocal, with the same multiplier: 24 bits of it are kept
        const spv::Id total_bits = m.bit_length(m.abs(total));
        const spv::Id up = m.sub(m.k32(24), total_bits);
        const spv::Id sum = m.shift(m.abs(total), up);
        const spv::Id rounded = as_measured ? m.shr(product_of(sum, setup.reciprocal), 5) : m.shr(m.add(m.mul(sum, setup.reciprocal), m.k64(0x42C000)), 23);
        const spv::Id carry = m.cmp(spv::OpSGreaterThanEqual, rounded, m.k64(1 << 24));
        const spv::Id result_exponent = m.add(m.add(m.sub(m.sub(largest, m.k32(27)), up), m.add(setup.reciprocal_exponent, m.k32(23))), m.select(carry, m.k32(1), m.k32(0)));
        return Weighted{ m.select(m.is_zero(total), m.k64(0), m.select(carry, m.shr(rounded, 1), rounded)), result_exponent, m.negative(total) };
    };

    // the value at the corner of the tile is corner.bits 2^corner.exponent
    const Weighted corner = weighted(0, true);
    valid = both(valid, m.cmp(spv::OpINotEqual, corner.bits, m.k64(0)));

    // The slopes are the same sum with the steps of the weights across and down a 16th of a pixel, rounded to 16 bits,
    // a half away from zero. Here they are for half a pixel, in eighths of the last of the 24 bits of the corner
    struct Slope {
        spv::Id bits, count, negative;
    };
    const auto slope_of = [&](int set) {
        const Weighted slope = weighted(set, false);
        const spv::Id rounded = m.shr(m.add(slope.bits, m.k64(0x80)), 8);
        const spv::Id count = m.sub(m.add(slope.exponent, m.k32(8 + 4 + 2)), corner.exponent);
        valid = both(valid, b.createBinOp(spv::OpLogicalOr, m.boolean, m.is_zero(rounded), m.cmp(spv::OpSLessThan, count, m.k32(36))));
        return Slope{ rounded, count, slope.negative };
    };
    const Slope across = slope_of(1), down = slope_of(2);
    // The slopes share a unit, an eighth of the last bit of the corner or 21 bits under the leading bit of the larger
    // of them, and what is under it is cut off, toward minus infinity. The value at the corner keeps its 24 bits
    const auto size = [&](const Slope &slope) { return m.select(m.is_zero(slope.bits), m.k32(0), m.add(m.bit_length(slope.bits), slope.count)); };
    const spv::Id coarser = m.smax(m.sub(m.smax(size(across), size(down)), m.k32(21)), m.k32(0));
    const auto cut = [&](spv::Id x) { return b.createBinOp(spv::OpShiftLeftLogical, m.i64, b.createBinOp(spv::OpShiftRightArithmetic, m.i64, x, coarser), coarser); };
    const auto units = [&](const Slope &slope) { return cut(m.shift(m.select(slope.negative, m.neg(slope.bits), slope.bits), slope.count)); };
    const auto center = [&](spv::Id offset) { return m.add(m.shl(m.widen(offset), 1), m.k64(1)); };
    const spv::Id start = m.shl(corner.bits, 3);
    const spv::Id value = m.add(m.add(m.select(corner.negative, m.neg(start), start), m.mul(units(across), center(dx))), m.mul(units(down), center(dy)));

    // and the value of the pixel is cut to 16 bits
    const spv::Id extra = m.smax(m.sub(m.bit_length(m.abs(value)), m.k32(16)), m.k32(0));
    const spv::Id kept = m.narrow(b.createBinOp(spv::OpShiftRightArithmetic, m.i64, m.abs(value), extra));
    const spv::Id result = b.createBuiltinCall(f32, glsl, GLSLstd450Ldexp, { b.createUnaryOp(spv::OpConvertSToF, f32, kept), m.add(m.sub(corner.exponent, m.k32(3)), extra) });
    return b.createTriOp(spv::OpSelect, f32, m.negative(value), b.createUnaryOp(spv::OpFNegate, f32, result), result);
}

namespace {

// The reciprocal of the 1 / w that a Vita divides an input by with perspective: 16 bits, a curve of the second degree
// in each of 16 ranges of 2048 values of the 16 bits of 1 / w, taken from the middle of the range. Measured on a Vita
// for all 32768 values, and the arithmetic of create_vita_perspective_division gives every one of them. For each
// range: the value at its middle in 64ths, the slope there in quarters and the curvature in halves.
constexpr uint32_t PERSPECTIVE_RECIPROCAL_CURVES[16][3] = {
    { 4067232, 15416, 466 },
    { 3834816, 13704, 391 },
    { 3627536, 12261, 331 },
    { 3441504, 11035, 282 },
    { 3273632, 9984, 243 },
    { 3121360, 9077, 211 },
    { 2982640, 8288, 184 },
    { 2855728, 7597, 161 },
    { 2739168, 6989, 142 },
    { 2631744, 6452, 126 },
    { 2532432, 5974, 112 },
    { 2440352, 5547, 100 },
    { 2354720, 5165, 90 },
    { 2274896, 4820, 81 },
    { 2200320, 4509, 73 },
    { 2130464, 4227, 67 },
};

} // namespace

spv::Id create_vita_perspective_division(spv::Builder &b, spv::Id value, spv::Id reciprocal_w, VitaPerspectiveTables &tables, spv::Id &valid) {
    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id u32 = b.makeUintType(32);
    const spv::Id boolean = b.makeBoolType();
    const int count = b.getNumComponents(value);
    const spv::Id type = b.getTypeId(value);
    const spv::Id utype = count > 1 ? b.makeVectorType(u32, count) : u32;
    const spv::Id btype = count > 1 ? b.makeVectorType(boolean, count) : boolean;
    const auto k = [&](uint32_t c) { return b.makeUintConstant(c); };
    const auto splat = [&](spv::Id scalar) { return count > 1 ? b.createCompositeConstruct(utype, std::vector<spv::Id>(count, scalar)) : scalar; };
    const auto ks = [&](uint32_t c) { return count > 1 ? b.makeCompositeConstant(utype, std::vector<spv::Id>(count, k(c))) : k(c); };
    const auto op = [&](spv::Op code, spv::Id a, spv::Id c) { return b.createBinOp(code, u32, a, c); };
    const auto ops = [&](spv::Op code, spv::Id a, spv::Id c) { return b.createBinOp(code, utype, a, c); };

    // 1 / w: the 16 bits of its mantissa, which pick the reciprocal
    const spv::Id w_bits = b.createUnaryOp(spv::OpBitcast, u32, reciprocal_w);
    const spv::Id w_exponent = op(spv::OpShiftRightLogical, w_bits, k(23));
    const spv::Id w_mantissa = op(spv::OpBitwiseAnd, op(spv::OpShiftRightLogical, w_bits, k(8)), k(0x7FFF));
    if (tables.curves == spv::NoResult) {
        const spv::Id table_type = b.makeArrayType(b.makeVectorType(u32, 3), k(16), 0);
        std::vector<spv::Id> rows;
        for (const auto &curve : PERSPECTIVE_RECIPROCAL_CURVES)
            rows.push_back(b.makeCompositeConstant(b.makeVectorType(u32, 3), { k(curve[0]), k(curve[1]), k(curve[2]) }));
        tables.curves = b.createVariable(spv::NoPrecision, spv::StorageClassPrivate, table_type, "vita_perspective_reciprocal_curves", b.makeCompositeConstant(table_type, rows));
    }
    if (tables.reciprocal == spv::NoResult) {
        // read once, into a variable (see the reciprocal of the area)
        const spv::Id row_once = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, b.makeVectorType(u32, 3), "vita_perspective_reciprocal_curve");
        b.createStore(b.createLoad(usse::utils::create_access_chain(b, spv::StorageClassPrivate, tables.curves, { op(spv::OpShiftRightLogical, w_mantissa, k(11)) }), spv::NoPrecision), row_once);
        const spv::Id row = b.createLoad(row_once, spv::NoPrecision);
        const spv::Id d = op(spv::OpBitwiseAnd, w_mantissa, k(2047));
        // Both products of the curve are sums of rows, one for each Booth digit (-2 to 2, from 3 bits) of one of
        // their factors: the size of the digit times the other factor, rounded where it is cut, then given the sign of
        // the digit. The sums are unsigned ones that wrap around: the reciprocal they end in is positive
        const auto add_row = [&](spv::Id sum, spv::Id digit, spv::Id factor, uint32_t round, uint32_t cut) {
            const spv::Id low = op(spv::OpBitwiseAnd, digit, k(1));
            const spv::Id middle = op(spv::OpBitwiseAnd, op(spv::OpShiftRightLogical, digit, k(1)), k(1));
            const spv::Id negative = op(spv::OpBitwiseAnd, op(spv::OpShiftRightLogical, digit, k(2)), k(1));
            const spv::Id one = op(spv::OpBitwiseXor, low, middle);
            const spv::Id two = op(spv::OpBitwiseAnd, op(spv::OpBitwiseXor, middle, negative), op(spv::OpBitwiseXor, one, k(1)));
            const spv::Id size = op(spv::OpIAdd, one, op(spv::OpShiftLeftLogical, two, k(1)));
            const spv::Id row_value = op(spv::OpShiftRightLogical, op(spv::OpIAdd, op(spv::OpIMul, size, factor), k(round)), k(cut));
            return op(spv::OpIAdd, sum, op(spv::OpISub, row_value, op(spv::OpIMul, op(spv::OpShiftLeftLogical, negative, k(1)), row_value)));
        };
        // The slope times e = d - 1024, in 32nds: bit 0 of e has a row of its own, the 10 bits over it make 5 digits.
        // A row is rounded to the nearest 32nd, half of one down
        const spv::Id slope = b.createCompositeExtract(row, u32, 1);
        spv::Id linear = op(spv::OpIMul, op(spv::OpBitwiseAnd, d, k(1)), op(spv::OpShiftRightLogical, op(spv::OpIAdd, slope, k(127)), k(8)));
        const spv::Id e_digits = op(spv::OpBitwiseAnd, op(spv::OpBitwiseXor, d, k(1024)), k(0x7FE));
        for (uint32_t i = 1; i <= 5; i++)
            linear = add_row(linear, op(spv::OpShiftRightLogical, e_digits, k(2 * i - 2)), op(spv::OpShiftLeftLogical, slope, k(2 * i)), 255, 9);
        // The square of e, cut of 10 bits. The squarer leaves out the partial products of bits 1 and 2 of e with
        // each other and adds 36 (35 to 38 give the same)
        const spv::Id e = op(spv::OpISub, d, k(1024));
        const spv::Id left_out = op(spv::OpBitwiseAnd, d, k(6));
        const spv::Id square = op(spv::OpShiftRightLogical, op(spv::OpISub, op(spv::OpIAdd, op(spv::OpIMul, e, e), k(36)), op(spv::OpIMul, left_out, left_out)), k(10));
        // The curvature times the square, in 64ths: the 5 digits are those of the curvature. A row is rounded to the
        // nearest 64th, half of one up
        const spv::Id curvature_digits = op(spv::OpShiftLeftLogical, b.createCompositeExtract(row, u32, 2), k(1));
        spv::Id quadratic = k(0);
        for (uint32_t i = 0; i < 5; i++)
            quadratic = add_row(quadratic, op(spv::OpShiftRightLogical, curvature_digits, k(2 * i)), op(spv::OpShiftLeftLogical, square, k(2 * i)), 64, 7);
        spv::Id curve = op(spv::OpISub, op(spv::OpIAdd, b.createCompositeExtract(row, u32, 0), quadratic), op(spv::OpShiftLeftLogical, linear, k(1)));
        curve = op(spv::OpShiftRightLogical, curve, k(6));
        // the reciprocal of a power of two is exact
        curve = b.createTriOp(spv::OpSelect, u32, b.createBinOp(spv::OpIEqual, boolean, w_mantissa, k(0)), k(65536), curve);
        tables.reciprocal = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, u32, "vita_perspective_reciprocal");
        b.createStore(curve, tables.reciprocal);
    }
    const spv::Id reciprocal = b.createLoad(tables.reciprocal, spv::NoPrecision);
    // 1 / w has to be a positive float, not a tiny one
    valid = b.createBinOp(spv::OpLogicalAnd, boolean, b.createBinOp(spv::OpUGreaterThan, boolean, w_exponent, k(0)), b.createBinOp(spv::OpULessThan, boolean, w_exponent, k(255)));

    // The 16 bits of the value times the reciprocal, cut to 16 bits. The multiplier of a Vita leaves out the bits of
    // its partial products under 2^11 and adds 0x6800 (no pixel off in the 250000 measured)
    const spv::Id bits = b.createUnaryOp(spv::OpBitcast, utype, value);
    const spv::Id sign = ops(spv::OpBitwiseAnd, bits, ks(0x80000000u));
    const spv::Id exponent = ops(spv::OpBitwiseAnd, ops(spv::OpShiftRightLogical, bits, ks(23)), ks(0xFF));
    const spv::Id mantissa = ops(spv::OpBitwiseOr, ops(spv::OpBitwiseAnd, ops(spv::OpShiftRightLogical, bits, ks(8)), ks(0x7FFF)), ks(0x8000));
    spv::Id product = ops(spv::OpIAdd, ops(spv::OpIMul, mantissa, splat(reciprocal)), ks(0x6800));
    for (uint32_t bit = 0; bit < 11; bit++) {
        const spv::Id left_out = ops(spv::OpShiftLeftLogical, ops(spv::OpBitwiseAnd, mantissa, ks((1u << (11 - bit)) - 1)), ks(bit));
        product = ops(spv::OpISub, product, ops(spv::OpIMul, left_out, splat(op(spv::OpBitwiseAnd, op(spv::OpShiftRightLogical, reciprocal, k(bit)), k(1)))));
    }
    const spv::Id high = b.createBinOp(spv::OpUGreaterThanEqual, btype, product, ks(0x80000000u));
    const spv::Id kept = b.createTriOp(spv::OpSelect, utype, high, ops(spv::OpShiftRightLogical, product, ks(16)), ops(spv::OpShiftRightLogical, product, ks(15)));
    // value / (1 / w) = kept 2^-15 2^(exponent - w_exponent), or half of that when the product was under 2^31. The
    // exponent of the result is biased by 127, plus 256 here to compare it as an unsigned one
    spv::Id result_exponent = ops(spv::OpISub, ops(spv::OpIAdd, exponent, ks(127 + 256)), splat(w_exponent));
    result_exponent = ops(spv::OpISub, result_exponent, b.createTriOp(spv::OpSelect, utype, high, ks(0), ks(1)));
    spv::Id result = ops(spv::OpBitwiseOr, sign, ops(spv::OpBitwiseOr, ops(spv::OpShiftLeftLogical, ops(spv::OpISub, result_exponent, ks(256)), ks(23)), ops(spv::OpShiftLeftLogical, ops(spv::OpBitwiseAnd, kept, ks(0x7FFF)), ks(8))));
    // a value of 0 (or a tiny one), and a result too small for a float, are 0
    const spv::Id zero = b.createBinOp(spv::OpLogicalOr, btype, b.createBinOp(spv::OpIEqual, btype, exponent, ks(0)), b.createBinOp(spv::OpULessThanEqual, btype, result_exponent, ks(256)));
    result = b.createTriOp(spv::OpSelect, utype, zero, sign, result);
    // a value that is not finite, or a result too large for a float, are not computed
    spv::Id fits = b.createBinOp(spv::OpLogicalAnd, btype, b.createBinOp(spv::OpINotEqual, btype, exponent, ks(255)), b.createBinOp(spv::OpULessThan, btype, result_exponent, ks(256 + 255)));
    if (count > 1)
        fits = b.createUnaryOp(spv::OpAll, boolean, fits);
    valid = b.createBinOp(spv::OpLogicalAnd, boolean, valid, fits);
    return b.createUnaryOp(spv::OpBitcast, type, result);
}

} // namespace shader

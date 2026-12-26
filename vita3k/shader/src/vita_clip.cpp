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

#include <shader/vita_clip.h>

#include <SPIRV/GLSL.std.450.h>
#include <shader/usse_utilities.h>

#include <cstdint>
#include <vector>

namespace shader {

namespace {

// 32-bit unsigned integers, one for each component of the floats worked on
struct Lanes {
    spv::Builder &b;
    int count;
    spv::Id f32, u32, boolean;
    spv::Id ftype, utype, btype;

    Lanes(spv::Builder &b, spv::Id value)
        : b(b)
        , count(b.getNumComponents(value))
        , f32(b.makeFloatType(32))
        , u32(b.makeUintType(32))
        , boolean(b.makeBoolType())
        , ftype(count > 1 ? b.makeVectorType(f32, count) : f32)
        , utype(count > 1 ? b.makeVectorType(u32, count) : u32)
        , btype(count > 1 ? b.makeVectorType(boolean, count) : boolean) {}

    spv::Id k(uint32_t c) const {
        const spv::Id scalar = b.makeUintConstant(c);
        return count > 1 ? b.makeCompositeConstant(utype, std::vector<spv::Id>(count, scalar)) : scalar;
    }
    spv::Id op(spv::Op code, spv::Id x, spv::Id y) const { return b.createBinOp(code, utype, x, y); }
    spv::Id cmp(spv::Op code, spv::Id x, spv::Id y) const { return b.createBinOp(code, btype, x, y); }
    spv::Id select(spv::Id condition, spv::Id x, spv::Id y) const { return b.createTriOp(spv::OpSelect, utype, condition, x, y); }
    spv::Id either(spv::Id x, spv::Id y) const { return b.createBinOp(spv::OpLogicalOr, btype, x, y); }
    spv::Id bits(spv::Id value) const { return b.createUnaryOp(spv::OpBitcast, utype, value); }
    spv::Id value(spv::Id bits) const { return b.createUnaryOp(spv::OpBitcast, ftype, bits); }
    spv::Id mantissa(spv::Id bits) const { return op(spv::OpBitwiseOr, op(spv::OpBitwiseAnd, bits, k(0x7FFFFF)), k(0x800000)); }
    spv::Id exponent(spv::Id bits) const { return op(spv::OpBitwiseAnd, op(spv::OpShiftRightLogical, bits, k(23)), k(0xFF)); }
    spv::Id sign(spv::Id bits) const { return op(spv::OpBitwiseAnd, bits, k(0x80000000)); }
    // the float of a sign, a biased exponent and 24 bits
    spv::Id pack(spv::Id sign, spv::Id exponent, spv::Id mantissa) const {
        return op(spv::OpBitwiseOr, sign, op(spv::OpBitwiseOr, op(spv::OpShiftLeftLogical, exponent, k(23)), op(spv::OpBitwiseAnd, mantissa, k(0x7FFFFF))));
    }
};

// For each of the 128 ranges of the mantissa of create_vita_clip_reciprocal: the reciprocal at its middle in 16ths of
// a unit of the 24 bits, the slope there and the curvature. With d the middle of the range in halves of its width
// (the mantissa is from 256 to 512 of them), these are 2^36 / d, 2^34 / d^2 and 2^34 / d^3 cut to integers: the first
// one two bits early and with 2 added there, the slope with the 3 2^32 / d^4 more that the line through the range
// has over the tangent. They give each reciprocal measured on a Vita, which is every mantissa there is.
struct ReciprocalCurves {
    uint32_t rows[128][3];
};
constexpr ReciprocalCurves reciprocal_curves() {
    ReciprocalCurves curves{};
    for (uint64_t range = 0; range < 128; range++) {
        const uint64_t d = 2 * (range + 128) + 1;
        const uint64_t one = 1ULL << 34;
        curves.rows[range][0] = static_cast<uint32_t>(4 * (one / d + 2));
        curves.rows[range][1] = static_cast<uint32_t>((one * d * d + 3 * (one >> 2)) / (d * d * d * d));
        curves.rows[range][2] = static_cast<uint32_t>(one / (d * d * d));
    }
    return curves;
}
constexpr ReciprocalCurves RECIPROCAL_CURVES = reciprocal_curves();

// body(i) for i from 0 to end - 1, both 32-bit unsigned integers
template <typename Body>
void for_each(spv::Builder &b, spv::Id end, const char *name, const Body &body) {
    const spv::Id u32 = b.makeUintType(32);
    const spv::Id iterator = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, u32, name);
    auto &loop = b.makeNewLoop();
    b.createStore(b.makeUintConstant(0), iterator);
    b.createBranch(true, &loop.head);
    b.setBuildPoint(&loop.head);
    const spv::Id more = b.createBinOp(spv::OpULessThan, b.makeBoolType(), b.createLoad(iterator, spv::NoPrecision), end);
    b.createLoopMerge(&loop.merge, &loop.continue_target, spv::LoopControlMaskNone, {});
    b.createConditionalBranch(more, &loop.body, &loop.merge);
    b.setBuildPoint(&loop.body);
    body(b.createLoad(iterator, spv::NoPrecision));
    b.createBranch(true, &loop.continue_target);
    b.setBuildPoint(&loop.continue_target);
    b.createStore(b.createBinOp(spv::OpIAdd, u32, b.createLoad(iterator, spv::NoPrecision), b.makeUintConstant(1)), iterator);
    b.createBranch(true, &loop.head);
    b.setBuildPoint(&loop.merge);
    b.closeLoop();
}

// x times y, for two floats. zero is 0 (see VitaClipArithmetic)
spv::Id multiply(spv::Builder &b, spv::Id x, spv::Id y, spv::Id zero) {
    const Lanes l(b, x);
    const spv::Id x_bits = l.bits(x), y_bits = l.bits(y);
    const spv::Id xm = l.mantissa(x_bits), ym = l.mantissa(y_bits);
    const spv::Id sum_var = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, l.u32, "vita_clip_columns");
    b.createStore(l.op(spv::OpIAdd, l.op(spv::OpIMul, l.op(spv::OpShiftRightLogical, xm, l.k(18)), ym), l.k(25)), sum_var);
    for_each(b, l.op(spv::OpIAdd, l.k(18), zero), "vita_clip_row", [&](spv::Id bit) {
        const spv::Id set = l.op(spv::OpBitwiseAnd, l.op(spv::OpShiftRightLogical, xm, bit), l.k(1));
        b.createStore(l.op(spv::OpIAdd, b.createLoad(sum_var, spv::NoPrecision), l.op(spv::OpIMul, set, l.op(spv::OpShiftRightLogical, ym, l.op(spv::OpISub, l.k(18), bit)))), sum_var);
    });
    const spv::Id sum = b.createLoad(sum_var, spv::NoPrecision);
    // 24 bits: the sum has 30 of them when the product of the mantissas reaches 2
    const spv::Id carried = l.cmp(spv::OpUGreaterThanEqual, sum, l.k(1U << 29));
    const spv::Id product = l.select(carried, l.op(spv::OpShiftRightLogical, sum, l.k(6)), l.op(spv::OpShiftRightLogical, sum, l.k(5)));
    // the biased exponent, which is over 0 for all a clipper is given
    const spv::Id raised = l.op(spv::OpIAdd, l.op(spv::OpIAdd, l.exponent(x_bits), l.exponent(y_bits)), l.select(carried, l.k(1), l.k(0)));
    const spv::Id packed = l.pack(l.sign(l.op(spv::OpBitwiseXor, x_bits, y_bits)), l.op(spv::OpISub, raised, l.k(127)), product);
    spv::Id none = l.either(l.cmp(spv::OpIEqual, l.exponent(x_bits), l.k(0)), l.cmp(spv::OpIEqual, l.exponent(y_bits), l.k(0)));
    none = l.either(none, l.cmp(spv::OpULessThanEqual, raised, l.k(127)));
    return l.value(l.select(none, l.k(0), packed));
}

// x plus y, for two floats
spv::Id add(spv::Builder &b, spv::Id glsl, spv::Id x, spv::Id y) {
    const Lanes l(b, x);
    const spv::Id x_bits = l.bits(x), y_bits = l.bits(y);
    // the larger one and the smaller one
    const spv::Id x_larger = l.cmp(spv::OpUGreaterThanEqual, l.op(spv::OpBitwiseAnd, x_bits, l.k(0x7FFFFFFF)), l.op(spv::OpBitwiseAnd, y_bits, l.k(0x7FFFFFFF)));
    const spv::Id larger = l.select(x_larger, x_bits, y_bits), smaller = l.select(x_larger, y_bits, x_bits);
    const spv::Id larger_exponent = l.exponent(larger);
    // in halves of a unit of the larger one
    const spv::Id distance = b.createBuiltinCall(l.utype, glsl, GLSLstd450UMin, { l.op(spv::OpISub, larger_exponent, l.exponent(smaller)), l.k(31) });
    const spv::Id doubled = l.op(spv::OpShiftLeftLogical, l.mantissa(larger), l.k(1));
    const spv::Id aligned = l.op(spv::OpShiftRightLogical, l.op(spv::OpShiftLeftLogical, l.mantissa(smaller), l.k(1)), distance);
    const spv::Id same_sign = l.cmp(spv::OpIEqual, l.sign(larger), l.sign(smaller));
    const spv::Id sum = l.select(same_sign, l.op(spv::OpIAdd, doubled, aligned), l.op(spv::OpISub, doubled, aligned));
    // back to 24 bits: bit 24 is the top one when the exponent stays
    const spv::Id top = b.createBuiltinCall(l.utype, glsl, GLSLstd450FindUMsb, { sum });
    const spv::Id shift_right = l.op(spv::OpISub, b.createBuiltinCall(l.utype, glsl, GLSLstd450UMax, { top, l.k(23) }), l.k(23));
    const spv::Id shift_left = l.op(spv::OpISub, l.k(23), b.createBuiltinCall(l.utype, glsl, GLSLstd450UMin, { top, l.k(23) }));
    const spv::Id mantissa = l.op(spv::OpShiftLeftLogical, l.op(spv::OpShiftRightLogical, sum, shift_right), shift_left);
    const spv::Id raised = l.op(spv::OpIAdd, larger_exponent, top);
    const spv::Id packed = l.pack(l.sign(larger), l.op(spv::OpISub, raised, l.k(24)), mantissa);
    const spv::Id none = l.either(l.cmp(spv::OpIEqual, sum, l.k(0)), l.cmp(spv::OpULessThanEqual, raised, l.k(24)));
    spv::Id result = l.select(none, l.k(0), packed);
    // a zero leaves the other one as it is
    result = l.select(l.cmp(spv::OpIEqual, l.exponent(smaller), l.k(0)), larger, result);
    return l.value(result);
}

// The body of a function of two vectors of 4 floats, the count of them that are used and zero: one(x, y, zero) for
// each float that is used, one after the other. The others are those of x.
//
// A driver writes a function out wherever it is called, and a loop whose count it knows as well: the multiplier and
// the adder written for whole vectors, with the rows of the multiplier in a line, are most of the second AMD's OpenGL
// driver takes to compile the geometry shader of each program at its first draw (RX 9070 XT). The counts are ones it
// cannot know, with zero.
template <typename One>
spv::Id for_each_float(spv::Builder &b, spv::Function *function, const One &one) {
    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id u32 = b.makeUintType(32);
    const spv::Id x = function->getParamId(0), y = function->getParamId(1), zero = function->getParamId(3);
    const spv::Id result = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, b.getTypeId(x), "vita_clip_result");
    b.createStore(x, result);
    for_each(b, b.createBinOp(spv::OpIAdd, u32, function->getParamId(2), zero), "vita_clip_float", [&](spv::Id index) {
        const spv::Id value = one(b.createBinOp(spv::OpVectorExtractDynamic, f32, x, index), b.createBinOp(spv::OpVectorExtractDynamic, f32, y, index), zero);
        b.createStore(value, b.createAccessChain(spv::StorageClassFunction, result, { index }));
    });
    return b.createLoad(result, spv::NoPrecision);
}

spv::Id reciprocal(spv::Builder &b, spv::Id x) {
    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id i32 = b.makeIntType(32);
    const spv::Id boolean = b.makeBoolType();
    const spv::Id row_type = b.makeVectorType(i32, 3);
    const spv::Id table_type = b.makeArrayType(row_type, b.makeUintConstant(128), 0);
    std::vector<spv::Id> rows;
    for (const auto &curve : RECIPROCAL_CURVES.rows)
        rows.push_back(b.makeCompositeConstant(row_type, { b.makeIntConstant(static_cast<int>(curve[0])), b.makeIntConstant(static_cast<int>(curve[1])), b.makeIntConstant(static_cast<int>(curve[2])) }));
    // a variable of the function that is only read: what makes GLSL of this declares it as a constant then, which a
    // compiler of GLSL needs to not fill it for every call
    const spv::Id table = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, table_type, "vita_clip_reciprocal_curves");
    b.createStore(b.makeCompositeConstant(table_type, rows), table);
    const auto k = [&](int c) { return b.makeIntConstant(c); };
    const auto op = [&](spv::Op code, spv::Id p, spv::Id q) { return b.createBinOp(code, i32, p, q); };
    const auto shr = [&](spv::Id p, int n) { return b.createBinOp(spv::OpShiftRightArithmetic, i32, p, k(n)); };
    const auto shl = [&](spv::Id p, int n) { return b.createBinOp(spv::OpShiftLeftLogical, i32, p, k(n)); };
    const auto is = [&](spv::Id p, int c) { return b.createBinOp(spv::OpIEqual, boolean, p, k(c)); };
    const auto either = [&](spv::Id p, spv::Id q) { return b.createBinOp(spv::OpLogicalOr, boolean, p, q); };
    const auto select = [&](spv::Id condition, spv::Id p, spv::Id q) { return b.createTriOp(spv::OpSelect, i32, condition, p, q); };

    const spv::Id bits = b.createUnaryOp(spv::OpBitcast, i32, x);
    const spv::Id mantissa = op(spv::OpBitwiseOr, op(spv::OpBitwiseAnd, bits, k(0x7FFFFF)), k(0x800000));
    const spv::Id exponent = op(spv::OpBitwiseAnd, shr(bits, 23), k(0xFF));
    // the range, and where the mantissa is from its middle
    // read once, into a variable: the GLSL would index the table again for every use of the row otherwise
    const spv::Id row_once = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, row_type, "vita_clip_reciprocal_curve");
    b.createStore(b.createLoad(usse::utils::create_access_chain(b, spv::StorageClassFunction, table, { op(spv::OpISub, shr(mantissa, 16), k(128)) }), spv::NoPrecision), row_once);
    const spv::Id row = b.createLoad(row_once, spv::NoPrecision);
    const spv::Id middle = b.createCompositeExtract(row, i32, 0), slope = b.createCompositeExtract(row, i32, 1), curvature = b.createCompositeExtract(row, i32, 2);
    const spv::Id e = op(spv::OpISub, op(spv::OpBitwiseAnd, mantissa, k(0xFFFF)), k(32768));
    // The size (0 to 2) and the sign of a Booth digit, from the three bits it is made of
    const auto digit_size = [&](spv::Id three) {
        const spv::Id one = either(either(is(three, 1), is(three, 2)), either(is(three, 5), is(three, 6)));
        return select(one, k(1), select(either(is(three, 3), is(three, 4)), k(2), k(0)));
    };
    const auto digit_negative = [&](spv::Id three) { return b.createBinOp(spv::OpSGreaterThanEqual, boolean, three, k(4)); };
    const auto with_sign = [&](spv::Id negative, spv::Id size) { return select(negative, b.createUnaryOp(spv::OpSNegate, i32, size), size); };
    // The slope times e: a row for each of the 8 Booth digits of e, which is the size of the digit times the slope,
    // rounded up where 13 bits of it are cut, then given the sign of the digit
    const spv::Id e_digits = op(spv::OpBitwiseAnd, shl(e, 1), k(0x1FFFF));
    spv::Id linear = k(0);
    for (int i = 0; i < 8; i++) {
        const spv::Id three = op(spv::OpBitwiseAnd, shr(e_digits, 2 * i), k(7));
        const spv::Id sized = op(spv::OpIMul, digit_size(three), slope);
        // the last row has no bit under the cut
        const spv::Id cut = 2 * i >= 13 ? shl(sized, 2 * i - 13) : shr(op(spv::OpIAdd, shl(sized, 2 * i), k(4095)), 13);
        linear = op(spv::OpIAdd, linear, with_sign(digit_negative(three), cut));
    }
    // The square of e without its two low bits, cut of 14 bits. Of the products of two of the 6 low bits the squarer
    // has those of 2^9 and over, counts those of 2^8 as 2^9 and has none of the others: a constant stands for them,
    // and half of it more with bit 1
    const spv::Id quarter = shr(e, 2);
    const auto bit = [&](int n) { return op(spv::OpBitwiseAnd, shr(quarter, n), k(1)); };
    const spv::Id low = op(spv::OpBitwiseAnd, quarter, k(63));
    const spv::Id low_square = op(spv::OpIAdd, op(spv::OpIMul, bit(4), op(spv::OpIAdd, bit(3), k(1))),
        op(spv::OpIMul, bit(5), op(spv::OpIAdd, op(spv::OpIAdd, bit(2), bit(3)), op(spv::OpIAdd, shl(bit(4), 1), k(2)))));
    const spv::Id whole_square = op(spv::OpISub, op(spv::OpIMul, quarter, quarter), op(spv::OpIMul, low, low));
    const spv::Id square = shr(op(spv::OpIAdd, op(spv::OpIAdd, whole_square, shl(low_square, 9)), op(spv::OpIAdd, shl(bit(1), 7), k(256))), 14);
    // The curvature times the square, in quarters of the unit of the slope times e: a row for bit 0 of the curvature
    // and one for each of the 6 Booth digits of the rest of it, which is the size of the digit times the square,
    // rounded to the nearest where its low bits are cut, then given the sign of the digit
    spv::Id quadratic = shr(op(spv::OpIAdd, op(spv::OpIMul, op(spv::OpBitwiseAnd, curvature, k(1)), square), k(128)), 8);
    const spv::Id curvature_digits = op(spv::OpBitwiseAnd, curvature, k(~1));
    for (int j = 0; j < 6; j++) {
        const spv::Id three = op(spv::OpBitwiseAnd, shr(curvature_digits, 2 * j), k(7));
        const spv::Id row = shr(op(spv::OpIAdd, shl(op(spv::OpIMul, digit_size(three), square), 2 * j), k(64)), 7);
        quadratic = op(spv::OpIAdd, quadratic, with_sign(digit_negative(three), row));
    }
    const spv::Id curve = shr(op(spv::OpIAdd, op(spv::OpISub, middle, linear), shr(quadratic, 2)), 4);
    // the reciprocal of a power of two is exact
    const spv::Id power = is(mantissa, 0x800000);
    const spv::Id result_mantissa = select(power, k(0x800000), curve);
    const spv::Id result_exponent = op(spv::OpISub, select(power, k(254), k(253)), exponent);
    spv::Id result = op(spv::OpBitwiseOr, op(spv::OpBitwiseAnd, bits, k(static_cast<int>(0x80000000))), op(spv::OpBitwiseOr, shl(result_exponent, 23), op(spv::OpBitwiseAnd, result_mantissa, k(0x7FFFFF))));
    return b.createUnaryOp(spv::OpBitcast, f32, result);
}

// A function of the shader, made where it is first called
template <typename Body>
spv::Function *make_function(spv::Builder &b, const char *name, spv::Id type, const std::vector<spv::Id> &parameters, const Body &body) {
    spv::Block *const caller = b.getBuildPoint();
    spv::Block *entry = nullptr;
    spv::Function *const function = b.makeFunctionEntry(spv::NoPrecision, type, name, spv::LinkageTypeMax, parameters, {}, &entry);
    b.makeReturn(false, body(function));
    b.setBuildPoint(caller);
    return function;
}

// The multiplier and the adder work on vectors of 4, which a shorter one fills by repeating its first float
spv::Id widen(spv::Builder &b, spv::Id value) {
    const int count = b.getNumComponents(value);
    const spv::Id v4 = b.makeVectorType(b.makeFloatType(32), 4);
    if (count == 4)
        return value;
    if (count == 1)
        return b.createCompositeConstruct(v4, { value, value, value, value });
    return b.createOp(spv::OpVectorShuffle, v4, { { true, value }, { true, value }, { false, 0 }, { false, 1 }, { false, count > 2 ? 2U : 0U }, { false, 0 } });
}

spv::Id narrow(spv::Builder &b, spv::Id value, int count) {
    const spv::Id f32 = b.makeFloatType(32);
    if (count == 4)
        return value;
    if (count == 1)
        return b.createCompositeExtract(value, f32, 0);
    std::vector<spv::IdImmediate> operands{ { true, value }, { true, value }, { false, 0 }, { false, 1 } };
    if (count > 2)
        operands.push_back({ false, 2 });
    return b.createOp(spv::OpVectorShuffle, b.makeVectorType(f32, count), operands);
}

} // namespace

// The count of floats of x that are used and zero, which the functions of the multiplier and of the adder take
static std::vector<spv::Id> with_counts(spv::Builder &b, const VitaClipArithmetic &arithmetic, spv::Id x, spv::Id y) {
    return { widen(b, x), widen(b, y), b.makeUintConstant(b.getNumComponents(x)), arithmetic.zero != spv::NoResult ? arithmetic.zero : b.makeUintConstant(0) };
}

spv::Id create_vita_clip_multiply(spv::Builder &b, VitaClipArithmetic &arithmetic, spv::Id x, spv::Id y) {
    const spv::Id v4 = b.makeVectorType(b.makeFloatType(32), 4);
    const spv::Id u32 = b.makeUintType(32);
    if (!arithmetic.multiply) {
        arithmetic.multiply = make_function(b, "vita_clip_multiply", v4, { v4, v4, u32, u32 }, [&](spv::Function *function) {
            return for_each_float(b, function, [&](spv::Id p, spv::Id q, spv::Id zero) { return multiply(b, p, q, zero); });
        });
    }
    return narrow(b, b.createFunctionCall(arithmetic.multiply, with_counts(b, arithmetic, x, y)), b.getNumComponents(x));
}

spv::Id create_vita_clip_add(spv::Builder &b, spv::Id glsl, VitaClipArithmetic &arithmetic, spv::Id x, spv::Id y) {
    const spv::Id v4 = b.makeVectorType(b.makeFloatType(32), 4);
    const spv::Id u32 = b.makeUintType(32);
    if (!arithmetic.add) {
        arithmetic.add = make_function(b, "vita_clip_add", v4, { v4, v4, u32, u32 }, [&](spv::Function *function) {
            return for_each_float(b, function, [&](spv::Id p, spv::Id q, spv::Id) { return add(b, glsl, p, q); });
        });
    }
    return narrow(b, b.createFunctionCall(arithmetic.add, with_counts(b, arithmetic, x, y)), b.getNumComponents(x));
}

spv::Id create_vita_clip_reciprocal(spv::Builder &b, VitaClipArithmetic &arithmetic, spv::Id x) {
    const spv::Id f32 = b.makeFloatType(32);
    if (!arithmetic.reciprocal)
        arithmetic.reciprocal = make_function(b, "vita_clip_reciprocal", f32, { f32 }, [&](spv::Function *function) { return reciprocal(b, function->getParamId(0)); });
    return b.createFunctionCall(arithmetic.reciprocal, { x });
}

} // namespace shader

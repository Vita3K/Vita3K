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

#include <shader/usse_program_analyzer.h>
#include <shader/usse_translator.h>

#include <SPIRV/SpvBuilder.h>

#include <shader/usse_types.h>
#include <util/log.h>

#include <bitset>
#include <vector>

using namespace shader;
using namespace usse;

spv::Id USSETranslatorVisitor::load(Operand op, const Imm4 dest_mask, const int shift_offset) {
    return utils::load(m_b, m_spirv_params, m_util_funcs, m_features, op, dest_mask, shift_offset);
}

void USSETranslatorVisitor::store(Operand dest, spv::Id source, std::uint8_t dest_mask, int shift_offset) {
    if (source == spv::NoResult || !is_predicated_per_component()) {
        utils::store(m_b, m_spirv_params, m_util_funcs, m_features, dest, source, dest_mask, shift_offset);
    } else if (dest.type == DataType::F16 && dest.bank != RegisterBank::FPINTERNAL && dest.bank != RegisterBank::INDEX) {
        store_halves_per_component(dest, source, dest_mask, shift_offset);
    } else {
        source = select_per_component(dest, source, dest_mask, shift_offset);
        utils::store(m_b, m_spirv_params, m_util_funcs, m_features, dest, source, dest_mask, shift_offset);
    }
}

bool USSETranslatorVisitor::is_predicated_per_component() const {
    // VMAD2, V32NMAD, V16NMAD, VMAD, VDP and VDUAL
    return (m_instr >> 59) <= 0b00101 && get_predicate(m_instr) == static_cast<std::uint8_t>(ExtPredicate::PN);
}

spv::Id USSETranslatorVisitor::load_component_predicate(int component) {
    Operand pred{};
    pred.bank = RegisterBank::PREDICATE;
    pred.num = component;
    return load(pred, 0b0001);
}

void USSETranslatorVisitor::store_halves_per_component(Operand dest, spv::Id source, std::uint8_t dest_mask, int shift_offset) {
    // The mask of a half float VMAD2 has a bit for each register, both of its halves use the predicate of the first one
    const bool whole_registers = (m_instr >> 59) == 0b00000;

    // Select between the packed registers: unpacking and packing a half that is not written could change a NaN
    Operand word = dest;
    word.type = DataType::UINT32;
    word.swizzle = SWIZZLE_CHANNEL_4_DEFAULT;

    spv::Id old_words[2] = { spv::NoResult, spv::NoResult };
    for (int i = 0; i < 2; i++) {
        if (dest_mask & (0b11 << (i * 2)))
            old_words[i] = load(word, 0b0001, shift_offset + i);
    }

    utils::store(m_b, m_spirv_params, m_util_funcs, m_features, dest, source, dest_mask, shift_offset);

    const spv::Id zero = m_b.makeUintConstant(0);
    for (int i = 0; i < 2; i++) {
        if (old_words[i] == spv::NoResult)
            continue;

        spv::Id written = zero;
        if (whole_registers) {
            written = m_b.createTriOp(spv::OpSelect, type_ui32, load_component_predicate(i * 2), m_b.makeUintConstant(0xFFFFFFFF), zero);
        } else {
            for (int half = 0; half < 2; half++) {
                if (!(dest_mask & (1 << (i * 2 + half))))
                    continue;
                const spv::Id bits = m_b.createTriOp(spv::OpSelect, type_ui32, load_component_predicate(i * 2 + half), m_b.makeUintConstant(0xFFFFU << (half * 16)), zero);
                written = m_b.createBinOp(spv::OpBitwiseOr, type_ui32, written, bits);
            }
        }

        const spv::Id new_word = load(word, 0b0001, shift_offset + i);
        const spv::Id new_bits = m_b.createBinOp(spv::OpBitwiseAnd, type_ui32, new_word, written);
        const spv::Id old_bits = m_b.createBinOp(spv::OpBitwiseAnd, type_ui32, old_words[i], m_b.createUnaryOp(spv::OpNot, type_ui32, written));
        utils::store(m_b, m_spirv_params, m_util_funcs, m_features, word, m_b.createBinOp(spv::OpBitwiseOr, type_ui32, new_bits, old_bits), 0b0001, shift_offset + i);
    }
}

spv::Id USSETranslatorVisitor::select_per_component(Operand dest, spv::Id source, std::uint8_t dest_mask, int shift_offset) {
    dest.swizzle = SWIZZLE_CHANNEL_4_DEFAULT;
    const spv::Id old_value = load(dest, dest_mask, shift_offset);
    if (old_value == spv::NoResult)
        return source;

    std::vector<spv::Id> conditions;
    for (int i = 0; i < 4; i++) {
        if (dest_mask & (1 << i))
            conditions.push_back(load_component_predicate(i));
    }

    // An index register holds a single integer
    if (dest.bank == RegisterBank::INDEX) {
        const spv::Id type = m_b.getTypeId(old_value);
        if (m_b.getNumComponents(source) > 1)
            source = m_b.createCompositeExtract(source, m_b.getContainedTypeId(m_b.getTypeId(source)), 0);
        if (m_b.getTypeId(source) != type)
            source = m_b.createUnaryOp(spv::OpBitcast, type, source);
        return m_b.createTriOp(spv::OpSelect, type, conditions[0], source, old_value);
    }

    // Like utils::store: a single component goes to all of the mask, and components beyond the mask are not stored
    const int comp_count = static_cast<int>(conditions.size());
    const spv::Id type = m_b.getTypeId(old_value);
    if (m_b.getNumComponents(source) == 1 && comp_count > 1) {
        source = m_b.smearScalar(spv::NoPrecision, source, type);
    } else if (m_b.getNumComponents(source) > comp_count) {
        std::vector<spv::Id> comps;
        for (int i = 0; i < comp_count; i++)
            comps.push_back(m_b.createCompositeExtract(source, type_f32, i));
        source = comp_count == 1 ? comps[0] : m_b.createCompositeConstruct(type, comps);
    }

    const spv::Id condition = comp_count == 1 ? conditions[0] : m_b.createCompositeConstruct(m_b.makeVectorType(m_b.makeBoolType(), comp_count), conditions);
    return m_b.createTriOp(spv::OpSelect, type, condition, source, old_value);
}

spv::Id USSETranslatorVisitor::swizzle_to_spv_comp(spv::Id composite, spv::Id type, SwizzleChannel swizzle) {
    switch (swizzle) {
    case SwizzleChannel::C_X:
    case SwizzleChannel::C_Y:
    case SwizzleChannel::C_Z:
    case SwizzleChannel::C_W:
        return m_b.createCompositeExtract(composite, type, static_cast<Imm4>(swizzle));

    // TODO: Implement these with OpCompositeExtract
    case SwizzleChannel::C_0: break;
    case SwizzleChannel::C_1: break;
    case SwizzleChannel::C_2: break;

    case SwizzleChannel::C_H: break;
    default: break;
    }

    LOG_WARN("Swizzle channel {} unsupported", static_cast<Imm4>(swizzle));
    return spv::NoResult;
}

size_t USSETranslatorVisitor::dest_mask_to_comp_count(Imm4 dest_mask) {
    std::bitset<4> bs(dest_mask);
    const auto bit_count = bs.count();
    return bit_count;
}

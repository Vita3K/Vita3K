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
    if (source != spv::NoResult && is_predicated_per_component())
        source = select_per_component(dest, source, dest_mask, shift_offset);

    utils::store(m_b, m_spirv_params, m_util_funcs, m_features, dest, source, dest_mask, shift_offset);
}

bool USSETranslatorVisitor::is_predicated_per_component() const {
    // VMAD2, V32NMAD, V16NMAD, VMAD, VDP and VDUAL
    return (m_instr >> 59) <= 0b00101 && get_predicate(m_instr) == static_cast<std::uint8_t>(ExtPredicate::PN);
}

spv::Id USSETranslatorVisitor::select_per_component(Operand dest, spv::Id source, std::uint8_t dest_mask, int shift_offset) {
    // The mask of a half float VMAD2 has a bit for each register, both of its halves use the predicate of the first one
    const bool is_vmad2 = (m_instr >> 59) == 0b00000;
    const bool whole_registers = is_vmad2 && dest.type == DataType::F16 && dest.bank != RegisterBank::FPINTERNAL;

    dest.swizzle = SWIZZLE_CHANNEL_4_DEFAULT;
    const spv::Id old_value = load(dest, dest_mask, shift_offset);
    if (old_value == spv::NoResult)
        return source;

    std::vector<spv::Id> conditions;
    for (int i = 0; i < 4; i++) {
        if (!(dest_mask & (1 << i)))
            continue;

        Operand pred{};
        pred.bank = RegisterBank::PREDICATE;
        pred.num = whole_registers ? (i & ~1) : i;
        conditions.push_back(load(pred, 0b0001));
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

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

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

using namespace shader::usse;

// An unpredicated VMAD2, which neither branches nor writes a predicate
constexpr uint64_t PLAIN = 1;

// An unpredicated BR, to offset words from itself
constexpr uint64_t branch(int32_t offset) {
    return (0b11111ULL << 59) | static_cast<uint32_t>(offset & ((1 << 20) - 1));
}

static void analyze_words(USSEBlockNode &root, const std::vector<uint64_t> &words) {
    analyze(root, static_cast<USSEOffset>(words.size() - 1), [&](USSEOffset offset) {
        return offset < words.size() ? words[offset] : 0;
    });
}

static const USSECodeNode &code_at(const USSEBlockNode &root, size_t index) {
    const USSEBaseNode *const node = root.children_at(index);
    EXPECT_EQ(node->node_type(), USSE_CODE_NODE);
    return *static_cast<const USSECodeNode *>(node);
}

// The code an unconditional branch goes to is kept: it was put in a node that was then dropped
TEST(UsseAnalyzer, the_code_at_a_forward_branch_destination_is_kept) {
    USSEBlockNode root(nullptr, 0);
    analyze_words(root, { PLAIN, branch(2), PLAIN, PLAIN, PLAIN });

    ASSERT_EQ(root.children_count(), 2u);
    EXPECT_EQ(code_at(root, 0).offset, 0u);
    EXPECT_EQ(code_at(root, 0).size, 1u);
    EXPECT_EQ(code_at(root, 1).offset, 3u);
    EXPECT_EQ(code_at(root, 1).size, 2u);
}

// A branch past the end of the block ends it, with nothing after the branch
TEST(UsseAnalyzer, a_branch_past_the_block_ends_it) {
    USSEBlockNode root(nullptr, 0);
    analyze_words(root, { PLAIN, PLAIN, branch(3), PLAIN });

    ASSERT_EQ(root.children_count(), 1u);
    EXPECT_EQ(code_at(root, 0).offset, 0u);
    EXPECT_EQ(code_at(root, 0).size, 2u);
}

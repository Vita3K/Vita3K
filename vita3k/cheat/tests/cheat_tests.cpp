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

#include <cheat/functions.h>
#include <cheat/search.h>

#include <mem/functions.h>
#include <mem/ptr.h>
#include <mem/state.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <system_error>

namespace {

constexpr uint32_t scratch_size = 0x1000;

class CheatTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(init(mem, false));
        state.launch_delay_frames = 0;

        scratch = alloc(mem, scratch_size, "cheat-tests");
        ASSERT_NE(scratch, 0u);
        memset(Ptr<uint8_t>(scratch).get(mem), 0, scratch_size);

        // A fixed name would let concurrent test processes delete each other's files.
        directory = fs::temp_directory_path() / fmt::format("vita3k-cheat-tests-{}-{}", std::chrono::steady_clock::now().time_since_epoch().count(), std::random_device{}());
        fs::create_directories(directory);
    }

    void TearDown() override {
        std::error_code error;
        fs::remove_all(directory, error);

        deinit_mem(mem);
    }

    fs::path write_named(const std::string &name, const std::string &contents) const {
        const auto path = directory / name;
        std::ofstream stream(path.c_str(), std::ios::binary | std::ios::trunc);
        stream << contents;
        return path;
    }

    // Writes a cheat file for `title_id` and hands back its path.
    fs::path write_file(const std::string &title_id, const std::string &contents) const {
        return write_named(title_id + ".psv", contents);
    }

    void run(const std::string &contents, uint32_t buttons = 0) {
        write_file(title_id, contents);
        ASSERT_TRUE(cheat::load(state, directory, title_id));
        cheat::set_enabled(state, true, mem, {});
        cheat::set_all_cheats_enabled(state, true, mem, {});
        cheat::set_buttons(state, buttons);
        cheat::apply(state, mem, {});
    }

    uint32_t at(uint32_t offset) const {
        return scratch + offset;
    }

    uint32_t read32(uint32_t offset) const {
        return *Ptr<uint32_t>(at(offset)).get(mem);
    }

    uint16_t read16(uint32_t offset) const {
        return *Ptr<uint16_t>(at(offset)).get(mem);
    }

    uint8_t read8(uint32_t offset) const {
        return *Ptr<uint8_t>(at(offset)).get(mem);
    }

    void write32(uint32_t offset, uint32_t value) const {
        *Ptr<uint32_t>(at(offset)).get(mem) = value;
    }

    const std::string title_id = "PCSA00001";
    MemState mem;
    Address scratch = 0;
    fs::path directory;
    CheatState state;
};

} // namespace

TEST_F(CheatTest, parses_declarations_and_codes) {
    const auto path = write_file(title_id,
        "# PCSA00001 Test Game\n"
        "\n"
        "_V0 Off by default\n"
        "$0200 81000000 0000000A\n"
        "$0200 81000004 0000000B\n"
        "\n"
        "_V1 On at boot\n"
        "$0100 81000008 00000063\n");

    const auto file = cheat::parse_cheat_file(path, title_id);

    ASSERT_EQ(file.cheats.size(), 2u);
    EXPECT_EQ(file.header, "PCSA00001 Test Game");
    EXPECT_EQ(file.cheats[0].name, "Off by default");
    EXPECT_FALSE(file.cheats[0].enabled_on_boot);
    EXPECT_EQ(file.cheats[0].lines.size(), 2u);
    EXPECT_EQ(file.cheats[1].name, "On at boot");
    EXPECT_TRUE(file.cheats[1].enabled_on_boot);
    EXPECT_EQ(file.cheats[1].lines[0].control, 0x0100);
    EXPECT_EQ(file.cheats[1].lines[0].first, 0x81000008u);
    EXPECT_EQ(file.cheats[1].lines[0].second, 0x63u);
}

TEST_F(CheatTest, drops_malformed_lines_and_empty_cheats) {
    const auto path = write_file(title_id,
        "_V0 Broken code\n"
        "$02OO 81000000 0000000A\n"
        "$0200 81000000\n"
        "$0200 81000004 0000000B\n"
        "\n"
        "_V0 No code at all\n");

    const auto file = cheat::parse_cheat_file(path, title_id);

    ASSERT_EQ(file.cheats.size(), 1u);
    EXPECT_EQ(file.cheats[0].name, "Broken code");
    EXPECT_TRUE(file.cheats[0].broken);
    ASSERT_EQ(file.cheats[0].lines.size(), 1u);
    EXPECT_EQ(file.cheats[0].lines[0].first, 0x81000004u);
}

TEST_F(CheatTest, a_malformed_condition_does_not_leave_its_write_unconditional) {
    run(fmt::format("_V1 Guarded\n"
                    "$D2OO {:08X} 00000001\n"
                    "$0200 {:08X} 0000002A\n",
        at(4), at(0)));

    EXPECT_EQ(read32(0), 0u);
    EXPECT_TRUE(cheat::snapshot(state).cheats[0].broken);
}

TEST_F(CheatTest, an_invalid_code_stops_the_whole_cheat_before_any_write) {
    run(fmt::format("_V1 Incomplete pointer write\n"
                    "$0200 {:08X} 0000002A\n"
                    "$3201 {:08X} 00000000\n",
        at(0), at(4)));

    EXPECT_EQ(read32(0), 0u);
    EXPECT_TRUE(cheat::snapshot(state).cheats[0].broken);
}

TEST_F(CheatTest, a_cheat_over_the_line_limit_is_broken_before_any_write) {
    std::string contents = "_V1 Too long\n";
    for (int i = 0; i < 4097; i++)
        contents += fmt::format("$0200 {:08X} 0000002A\n", at(0));
    run(contents);

    EXPECT_EQ(read32(0), 0u);
    EXPECT_TRUE(cheat::snapshot(state).cheats[0].broken);
}

TEST_F(CheatTest, a_cheat_that_cannot_be_interpreted_is_flagged_once_loaded) {
    write_file(title_id,
        "_V0 Unsupported code type\n"
        "$F000 00000000 00000000\n");

    // The cheat manager reads the flag before the cheat is ever turned on.
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    EXPECT_TRUE(cheat::snapshot(state).cheats[0].broken);
}

TEST_F(CheatTest, a_cheat_repeating_too_many_writes_is_broken_before_any_write) {
    run(fmt::format("_V1 Too many repeats\n"
                    "$0200 {:08X} 0000002A\n"
                    "$4201 {:08X} 00000001\n"
                    "$FFFF 00000000 00000000\n"
                    "$4201 {:08X} 00000001\n"
                    "$FFFF 00000000 00000000\n",
        at(0), at(4), at(8)));

    EXPECT_EQ(read32(0), 0u);
    EXPECT_TRUE(cheat::snapshot(state).cheats[0].broken);
}

TEST_F(CheatTest, a_file_only_prefixed_with_the_title_id_is_not_picked) {
    write_named(title_id + "-backup.psv", "_V0 Backup\n$0200 81000000 0000000A\n");

    EXPECT_TRUE(cheat::find_cheat_file(directory, title_id).empty());
}

TEST_F(CheatTest, only_boot_cheats_are_on_after_load) {
    write_file(title_id,
        "_V0 Off\n"
        "$0200 81000000 0000000A\n"
        "_V1 On\n"
        "$0200 81000004 0000000B\n");

    ASSERT_TRUE(cheat::load(state, directory, title_id));

    EXPECT_EQ(cheat::enabled_cheat_count(state), 1u);
    const auto file = cheat::snapshot(state);
    EXPECT_FALSE(file.cheats[0].enabled);
    EXPECT_TRUE(file.cheats[1].enabled);
}

TEST_F(CheatTest, write_code_honours_the_value_width) {
    write32(0, 0xFFFFFFFF);
    write32(4, 0xFFFFFFFF);
    write32(8, 0xFFFFFFFF);

    run(fmt::format("_V1 Write\n"
                    "$0000 {:08X} 000000AB\n"
                    "$0100 {:08X} 0000CDEF\n"
                    "$0200 {:08X} 12345678\n",
        at(0), at(4), at(8)));

    EXPECT_EQ(read8(0), 0xAB);
    EXPECT_EQ(read32(0), 0xFFFFFFAB);
    EXPECT_EQ(read16(4), 0xCDEF);
    EXPECT_EQ(read32(8), 0x12345678u);
}

TEST_F(CheatTest, mov_code_copies_the_source_to_the_destination) {
    write32(4, 0x0BADF00D);

    run(fmt::format("_V1 Mov\n"
                    "$5200 {:08X} {:08X}\n",
        at(0), at(4)));

    EXPECT_EQ(read32(0), 0x0BADF00Du);
}

TEST_F(CheatTest, compression_code_steps_the_address_and_the_value) {
    run(fmt::format("_V1 Compression\n"
                    "$4201 {:08X} 00000010\n"
                    "$0003 00000004 00000001\n",
        at(0)));

    EXPECT_EQ(read32(0), 0x10u);
    EXPECT_EQ(read32(4), 0x11u);
    EXPECT_EQ(read32(8), 0x12u);
    EXPECT_EQ(read32(12), 0u);
}

TEST_F(CheatTest, reads_only_the_section_of_the_requested_title) {
    const auto path = write_named("cheat.db",
        "########################################\n"
        ">>>Start Of VitaCheat Database (v0.1)<<<\n"
        "########################################\n"
        "_S PCSA00001\n"
        "_V0 Mine\n"
        "$0200 81000000 0000000A\n"
        "\n"
        "_S PCSA00002 Another Game\n"
        "_V1 Not mine\n"
        "$0200 81000004 0000000B\n");

    const auto mine = cheat::parse_cheat_file(path, title_id);
    ASSERT_EQ(mine.cheats.size(), 1u);
    EXPECT_EQ(mine.cheats[0].name, "Mine");
    EXPECT_FALSE(mine.cheats[0].enabled_on_boot);
    // The banner of the database is not the header of this game.
    EXPECT_TRUE(mine.header.empty());

    // The title id of a `_S` line can be followed by a game name.
    const auto other = cheat::parse_cheat_file(path, "PCSA00002");
    ASSERT_EQ(other.cheats.size(), 1u);
    EXPECT_EQ(other.cheats[0].name, "Not mine");
    EXPECT_TRUE(other.cheats[0].enabled_on_boot);

    EXPECT_TRUE(cheat::parse_cheat_file(path, "PCSA09999").cheats.empty());
}

TEST_F(CheatTest, finds_a_combined_database_by_its_section) {
    write_named("cheat.db",
        "_S PCSA00002\n"
        "_V0 Not mine\n"
        "$0200 81000000 0000000A\n"
        "_S PCSA00001\n"
        "_V0 Mine\n"
        "$0200 81000004 0000000B\n");

    EXPECT_EQ(fs_utils::path_to_utf8(cheat::find_cheat_file(directory, title_id).filename()), "cheat.db");
    EXPECT_TRUE(cheat::find_cheat_file(directory, "PCSA09999").empty());
}

TEST_F(CheatTest, a_file_named_after_the_title_wins_over_a_combined_database) {
    write_named("cheat.db", "_S PCSA00001\n_V0 From the database\n$0200 81000000 0000000A\n");
    write_file(title_id, "_V0 From its own file\n$0200 81000000 0000000A\n");

    const auto path = cheat::find_cheat_file(directory, title_id);
    EXPECT_EQ(fs_utils::path_to_utf8(path.filename()), title_id + ".psv");
}

TEST_F(CheatTest, saving_a_combined_database_leaves_the_other_sections_alone) {
    const auto path = write_named("cheat.db",
        "_S PCSA00001\n"
        "_V0 Mine\n"
        "$0200 81000000 0000000A\n"
        "_S PCSA00002\n"
        "_V1 Not mine\n"
        "$0200 81000004 0000000B\n");

    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_cheat_enabled(state, 0, true, mem, {});
    ASSERT_TRUE(cheat::save(state));

    const auto mine = cheat::parse_cheat_file(path, title_id);
    ASSERT_EQ(mine.cheats.size(), 1u);
    EXPECT_TRUE(mine.cheats[0].enabled_on_boot);

    const auto other = cheat::parse_cheat_file(path, "PCSA00002");
    ASSERT_EQ(other.cheats.size(), 1u);
    EXPECT_TRUE(other.cheats[0].enabled_on_boot);
}

TEST_F(CheatTest, pointer_compression_repeats_a_write_through_a_pointer) {
    // Shape the databases use: a pointer block, the `$77` line carrying the value, then the gaps.
    write32(0, at(0x40));

    run(fmt::format("_V1 Pointer compression\n"
                    "$7001 {:08X} 00000020\n"
                    "$7701 00000000 00000003\n"
                    "$0004 00000001 00000000\n",
        at(0)));

    // The 8-bit value 3 written four times, one byte apart.
    EXPECT_EQ(read32(0x60), 0x03030303u);
}

TEST_F(CheatTest, pointer_compression_follows_two_levels_and_steps_the_value) {
    write32(0, at(0x40));
    write32(0x78, at(0x100));

    run(fmt::format("_V1 Two levels\n"
                    "$7202 {:08X} 00000038\n"
                    "$7000 00000000 00000010\n"
                    "$7702 00000000 0000000A\n"
                    "$0003 00000004 00000001\n",
        at(0)));

    EXPECT_EQ(read32(0x110), 0x0Au);
    EXPECT_EQ(read32(0x114), 0x0Bu);
    EXPECT_EQ(read32(0x118), 0x0Cu);
}

TEST_F(CheatTest, pointer_write_follows_three_levels) {
    write32(0, at(0x40));
    write32(0x50, at(0x80));
    write32(0xA0, at(0x100));

    run(fmt::format("_V1 Three levels\n"
                    "$3203 {:08X} 00000010\n"
                    "$3200 00000000 00000020\n"
                    "$3200 00000000 00000030\n"
                    "$3300 00000000 01010101\n",
        at(0)));

    EXPECT_EQ(read32(0x130), 0x01010101u);
}

TEST_F(CheatTest, pointer_write_follows_one_level) {
    // The pointer at offset 0 points at offset 0x40, the code writes 0x20 past it.
    write32(0, at(0x40));

    run(fmt::format("_V1 Pointer write\n"
                    "$3201 {:08X} 00000020\n"
                    "$3300 00000000 CAFEBABE\n",
        at(0)));

    EXPECT_EQ(read32(0x60), 0xCAFEBABEu);
}

TEST_F(CheatTest, pointer_write_through_a_null_pointer_is_skipped) {
    // The pointer at offset 0 is still null, so the code would write to the null page at 0x20.
    run(fmt::format("_V1 Null pointer write\n"
                    "$3201 {:08X} 00000020\n"
                    "$3300 00000000 CAFEBABE\n"
                    "$0200 {:08X} 0000000B\n",
        at(0), at(4)));

    // The null pages are never mapped, so a store there would have ended the test. The code after it
    // still runs.
    EXPECT_EQ(read32(4), 0xBu);
}

TEST_F(CheatTest, pointer_write_follows_two_levels_of_plain_continuation_lines) {
    // Layout the published databases use: follow-up lines leave their control word at `$0000`.
    write32(0, at(0x40));
    write32(0x40 + 0x5C, at(0x200));

    run(fmt::format("_V1 Two levels\n"
                    "$3202 {:08X} 0000005C\n"
                    "$0000 00000000 00000100\n"
                    "$0000 00000000 60BABE00\n",
        at(0)));

    EXPECT_EQ(read32(0x200 + 0x100), 0x60BABE00u);
}

TEST_F(CheatTest, condition_skips_every_line_of_the_pointer_write_it_guards) {
    write32(0x400, 0xFFFFFFFF);

    // A failed condition must skip the whole pointer write, but not the code below it.
    run(fmt::format("_V1 Guarded pointer write\n"
                    "$D201 {:08X} 12345678\n"
                    "$3202 {:08X} 0000005C\n"
                    "$0000 {:08X} 000000AB\n"
                    "$0000 00000000 3F6F0000\n"
                    "$0200 {:08X} 0000002A\n",
        at(0), at(0), at(0x400), at(0x500)));

    EXPECT_EQ(read32(0x400), 0xFFFFFFFFu);
    EXPECT_EQ(read32(0x500), 0x2Au);
}

TEST_F(CheatTest, pointer_mov_copies_through_both_chains) {
    write32(0, at(0x40)); // destination pointer
    write32(4, at(0x80)); // source pointer
    write32(0x84, 0x11223344);

    run(fmt::format("_V1 Pointer mov\n"
                    "$8201 {:08X} 00000004\n"
                    "$8800 00000000 00000000\n"
                    "$8601 {:08X} 00000004\n"
                    "$8900 00000000 00000000\n",
        at(0), at(4)));

    EXPECT_EQ(read32(0x44), 0x11223344u);
}

TEST_F(CheatTest, condition_guards_the_related_lines) {
    write32(0, 5);

    run(fmt::format("_V1 Condition\n"
                    "$D201 {:08X} 00000005\n"
                    "$0200 {:08X} 00000001\n"
                    "$D201 {:08X} 00000006\n"
                    "$0200 {:08X} 00000002\n"
                    "$0200 {:08X} 00000003\n",
        at(0), at(4), at(0), at(8), at(12)));

    EXPECT_EQ(read32(4), 1u); // guarded by a condition that holds
    EXPECT_EQ(read32(8), 0u); // guarded by a condition that does not
    EXPECT_EQ(read32(12), 3u); // past the guarded line, runs either way
}

TEST_F(CheatTest, button_pad_code_needs_every_button_of_the_mask) {
    const auto codes = fmt::format("_V1 Button\n"
                                   "$C201 00000001 00000300\n"
                                   "$0200 {:08X} 00000007\n",
        at(0));

    run(codes, 0x100);
    EXPECT_EQ(read32(0), 0u);

    cheat::set_buttons(state, 0x300);
    cheat::apply(state, mem, {});
    EXPECT_EQ(read32(0), 7u);
}

TEST_F(CheatTest, arm_write_is_undone_when_the_cheat_is_turned_off) {
    write32(0, 0xE1A00000);

    size_t invalidated = 0;
    const cheat::JitInvalidate invalidate = [&invalidated](uint32_t, size_t) { ++invalidated; };

    write_file(title_id,
        fmt::format("_V1 Nop it out\n"
                    "$A200 {:08X} EA01D709\n",
            at(0)));
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_enabled(state, true, mem, invalidate);

    cheat::apply(state, mem, invalidate);
    EXPECT_EQ(read32(0), 0xEA01D709u);
    EXPECT_EQ(invalidated, 1u);

    // Running it again must not patch anything, the instruction is already there.
    cheat::apply(state, mem, invalidate);
    EXPECT_EQ(invalidated, 1u);

    cheat::set_cheat_enabled(state, 0, false, mem, invalidate);
    EXPECT_EQ(read32(0), 0xE1A00000u);
    EXPECT_EQ(invalidated, 2u);
}

TEST_F(CheatTest, master_switch_stops_and_restores_every_cheat) {
    run(fmt::format("_V1 Freeze\n"
                    "$0200 {:08X} 00000063\n",
        at(0)));

    EXPECT_EQ(read32(0), 0x63u);

    cheat::set_enabled(state, false, mem, {});
    write32(0, 0);
    cheat::apply(state, mem, {});
    EXPECT_EQ(read32(0), 0u);
}

TEST_F(CheatTest, saving_rewrites_the_boot_markers_only) {
    const auto path = write_file(title_id,
        "# PCSA00001 Test Game\r\n"
        "_V0 First\r\n"
        "$0200 81000000 0000000A\r\n"
        "_V1 Second\r\n"
        "$0200 81000004 0000000B\r\n");

    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_cheat_enabled(state, 0, true, mem, {});
    cheat::set_cheat_enabled(state, 1, false, mem, {});
    ASSERT_TRUE(cheat::save(state));

    const auto saved = cheat::parse_cheat_file(path, title_id);
    ASSERT_EQ(saved.cheats.size(), 2u);
    EXPECT_TRUE(saved.cheats[0].enabled_on_boot);
    EXPECT_FALSE(saved.cheats[1].enabled_on_boot);
    EXPECT_EQ(saved.header, "PCSA00001 Test Game");
    EXPECT_EQ(saved.cheats[0].lines[0].first, 0x81000000u);
    EXPECT_FALSE(fs::exists(fs::path(path) += ".tmp"));
}

TEST_F(CheatTest, saving_accepts_lowercase_markers) {
    const auto path = write_file(title_id,
        "\xEF\xBB\xBF_v0 Lowercase\n"
        "$0200 81000000 0000000A\n");

    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_cheat_enabled(state, 0, true, mem, {});
    ASSERT_TRUE(cheat::save(state));

    const auto saved = cheat::parse_cheat_file(path, title_id);
    ASSERT_EQ(saved.cheats.size(), 1u);
    EXPECT_TRUE(saved.cheats[0].enabled_on_boot);
}

TEST_F(CheatTest, arm_writes_sharing_an_address_restore_the_real_original) {
    write32(0, 0xE1A00000);

    run(fmt::format("_V1 First\n"
                    "$A200 {:08X} 11111111\n"
                    "_V1 Second\n"
                    "$A200 {:08X} 22222222\n",
        at(0), at(0)));
    EXPECT_EQ(read32(0), 0x22222222u);

    cheat::set_cheat_enabled(state, 0, false, mem, {});
    cheat::apply(state, mem, {});
    EXPECT_EQ(read32(0), 0x22222222u);

    cheat::set_cheat_enabled(state, 1, false, mem, {});
    EXPECT_EQ(read32(0), 0xE1A00000u);
}

TEST_F(CheatTest, overlapping_arm_writes_of_different_sizes_restore_the_real_original) {
    write32(0, 0xE1A00000);

    run(fmt::format("_V1 Thumb\n"
                    "$A100 {:08X} 0000BF00\n"
                    "_V1 ARM\n"
                    "$A200 {:08X} 22222222\n",
        at(0), at(0)));
    EXPECT_EQ(read32(0), 0x22222222u);

    // The 16-bit patch is undone first, the 32-bit one must not bring its bytes back.
    cheat::set_enabled(state, false, mem, {});
    EXPECT_EQ(read32(0), 0xE1A00000u);
}

TEST_F(CheatTest, arm_writes_of_different_sizes_in_one_cheat_are_all_undone) {
    write32(0, 0xE1A00000);

    run(fmt::format("_V1 Both sizes\n"
                    "$A100 {:08X} 0000BF00\n"
                    "$A200 {:08X} 22222222\n",
        at(0), at(0)));
    EXPECT_EQ(read32(0), 0x22222222u);

    cheat::set_cheat_enabled(state, 0, false, mem, {});
    EXPECT_EQ(read32(0), 0xE1A00000u);
}

TEST_F(CheatTest, relative_base_only_resolves_the_main_executable) {
    CheatModule main_module;
    main_module.name = "eboot";
    main_module.segments[1] = { at(0x100), 0x100 };
    cheat::add_module(state, main_module);

    CheatModule second_module;
    second_module.name = "second";
    second_module.segments[0] = { at(0x200), 0x100 };
    cheat::add_module(state, second_module);

    run("_V1 Main executable\n"
        "$B200 00000001 00000000\n"
        "$0200 00000010 0000002A\n"
        "_V1 Second module\n"
        "$B201 00000000 00000000\n"
        "$0200 00000020 0000002B\n");

    EXPECT_EQ(read32(0x110), 0x2Au);
    EXPECT_EQ(read32(0x120), 0u);
    EXPECT_EQ(read32(0x220), 0u);

    const auto file = cheat::snapshot(state);
    EXPECT_FALSE(file.cheats[0].broken);
    EXPECT_TRUE(file.cheats[1].broken);
}

TEST_F(CheatTest, relative_base_reaches_every_segment_of_the_module_info) {
    CheatModule main_module;
    main_module.name = "eboot";
    main_module.segments[3] = { at(0x300), 0x100 };
    cheat::add_module(state, main_module);

    run("_V1 Last segment\n"
        "$B200 00000003 00000000\n"
        "$0200 00000010 0000002A\n");

    EXPECT_EQ(read32(0x310), 0x2Au);
}

TEST_F(CheatTest, a_skipped_guard_still_sets_the_relative_base_it_covers) {
    CheatModule main_module;
    main_module.name = "eboot";
    main_module.segments[1] = { at(0x100), 0x100 };
    cheat::add_module(state, main_module);

    run("_V1 Guarded base\n"
        "$C201 00000000 00000100\n"
        "$B200 00000001 00000000\n"
        "$0200 00000010 0000002A\n"
        "$0200 00000020 0000002B\n");

    EXPECT_EQ(read32(0x110), 0u);
    EXPECT_EQ(read32(0x120), 0x2Bu);
}

TEST_F(CheatTest, a_held_guard_runs_the_relative_base_and_the_code_it_covers) {
    CheatModule main_module;
    main_module.name = "eboot";
    main_module.segments[1] = { at(0x100), 0x100 };
    cheat::add_module(state, main_module);

    run("_V1 Guarded base\n"
        "$C201 00000000 00000100\n"
        "$B200 00000001 00000000\n"
        "$0200 00000010 0000002A\n"
        "$0200 00000020 0000002B\n",
        0x100);

    EXPECT_EQ(read32(0x110), 0x2Au);
    EXPECT_EQ(read32(0x120), 0x2Bu);
}

TEST_F(CheatTest, turning_one_arm_cheat_off_keeps_the_patch_another_one_still_wants) {
    write32(0, 0xE1A00000);

    run(fmt::format("_V1 First\n"
                    "$A200 {:08X} 11111111\n"
                    "_V1 Second\n"
                    "$A200 {:08X} 22222222\n",
        at(0), at(0)));
    EXPECT_EQ(read32(0), 0x22222222u);

    cheat::set_cheat_enabled(state, 1, false, mem, {});
    EXPECT_EQ(read32(0), 0x11111111u);

    cheat::set_cheat_enabled(state, 0, false, mem, {});
    EXPECT_EQ(read32(0), 0xE1A00000u);
}

TEST_F(CheatTest, nothing_is_written_until_the_game_has_presented_enough_frames) {
    state.launch_delay_frames = 3;
    write_file(title_id, fmt::format("_V1 Money\n$0200 {:08X} 0000002A\n", at(0)));
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_enabled(state, true, mem, {});

    state.count_frame();
    state.count_frame();
    cheat::apply(state, mem, {});
    EXPECT_EQ(read32(0), 0u);

    state.count_frame();
    cheat::apply(state, mem, {});
    EXPECT_EQ(read32(0), 0x2Au);
}

TEST_F(CheatTest, unloading_restarts_the_frame_count) {
    state.launch_delay_frames = 1;
    write_file(title_id, fmt::format("_V1 Money\n$0200 {:08X} 0000002A\n", at(0)));
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_enabled(state, true, mem, {});
    state.count_frame();
    cheat::apply(state, mem, {});
    ASSERT_EQ(read32(0), 0x2Au);

    write32(0, 0);
    cheat::unload(state);
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_enabled(state, true, mem, {});
    cheat::apply(state, mem, {});
    EXPECT_EQ(read32(0), 0u);
}

TEST_F(CheatTest, lists_every_game_with_the_file_that_wins_for_it) {
    write_named("cheat.db",
        "_S PCSA00001 From the database\n"
        "_V0 Hidden\n"
        "$0200 81000000 0000000A\n"
        "_S PCSB00002 Second Game\n"
        "_V0 Listed\n"
        "$0200 81000000 0000000A\n");
    write_file(title_id, "# PCSA00001 First Game\n_V0 Mine\n$0200 81000000 0000000A\n");
    write_named("notes.psv", "_V0 Not a game\n$0200 81000000 0000000A\n");

    const auto games = cheat::list_cheat_games(directory);
    ASSERT_EQ(games.size(), 2u);
    EXPECT_EQ(games[0].title_id, title_id);
    EXPECT_EQ(games[0].name, "First Game");
    EXPECT_EQ(games[0].path, cheat::find_cheat_file(directory, title_id));
    EXPECT_EQ(games[1].title_id, "PCSB00002");
    EXPECT_EQ(games[1].name, "Second Game");
    EXPECT_EQ(fs_utils::path_to_utf8(games[1].path.filename()), "cheat.db");
}

TEST_F(CheatTest, appending_to_a_database_lands_at_the_end_of_the_section) {
    const auto path = write_named("cheat.db",
        "_S PCSA00001\r\n"
        "_V1 First\r\n"
        "$0200 81000000 0000000A\r\n"
        "\r\n"
        "_S PCSA00002\r\n"
        "_V1 Other\r\n"
        "$0200 81000004 0000000B\r\n");

    cheat::Cheat added;
    added.name = "Found";
    added.lines.push_back(cheat::make_write_code(0x81000010, cheat::SearchType::u16, 0x1234));
    ASSERT_TRUE(cheat::append_cheat(path, title_id, added));

    const auto mine = cheat::parse_cheat_file(path, title_id);
    ASSERT_EQ(mine.cheats.size(), 2u);
    EXPECT_EQ(mine.cheats[1].name, "Found");
    EXPECT_EQ(cheat::format_code_line(mine.cheats[1].lines[0]), "$0100 81000010 00001234");
    EXPECT_EQ(cheat::parse_cheat_file(path, "PCSA00002").cheats.size(), 1u);

    std::ifstream stream(path.c_str(), std::ios::binary);
    const std::string contents((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    EXPECT_NE(contents.find("$0200 81000000 0000000A\r\n_V0 Found\r\n$0100 81000010 00001234\r\n\r\n_S PCSA00002"), std::string::npos);
}

TEST_F(CheatTest, adding_a_cheat_while_running_keeps_the_other_toggles) {
    write_file(title_id, fmt::format("_V0 First\n$0200 {:08X} 00000001\n_V0 Second\n$0200 {:08X} 00000002\n", at(0), at(4)));
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_enabled(state, true, mem, {});
    cheat::set_cheat_enabled(state, 1, true, mem, {});

    cheat::Cheat added;
    added.name = "Found";
    added.enabled = true;
    added.lines.push_back(cheat::make_write_code(at(8), cheat::SearchType::u32, 3));
    ASSERT_TRUE(cheat::add_cheat(state, directory, title_id, added, mem, {}));
    cheat::apply(state, mem, {});

    EXPECT_EQ(read32(0), 0u);
    EXPECT_EQ(read32(4), 2u);
    EXPECT_EQ(read32(8), 3u);
    EXPECT_EQ(cheat::enabled_cheat_count(state), 2u);
}

TEST_F(CheatTest, adding_a_cheat_creates_the_file_of_a_game_without_one) {
    cheat::Cheat added;
    added.name = "Found";
    added.lines.push_back(cheat::make_write_code(at(0), cheat::SearchType::u8, 0xFF));
    ASSERT_TRUE(cheat::add_cheat(state, directory, title_id, added, mem, {}));

    const auto file = cheat::parse_cheat_file(directory / (title_id + ".psv"), title_id);
    ASSERT_EQ(file.cheats.size(), 1u);
    EXPECT_EQ(file.header, title_id);
}

TEST_F(CheatTest, an_added_cheat_is_for_the_running_version) {
    const std::string other = "# Version: 1.33\n# NID: 0x11111111\n_V0 Other\n$0200 81000000 00000001\n";
    const auto path = write_file(title_id, other);
    cheat::set_executable(state, "01.00", 0x22222222);
    ASSERT_TRUE(cheat::load(state, directory, title_id));

    cheat::Cheat added;
    added.name = "Found";
    added.enabled = true;
    added.lines.push_back(cheat::make_write_code(at(0), cheat::SearchType::u32, 2));
    ASSERT_TRUE(cheat::add_cheat(state, directory, title_id, added, mem, {}));
    added.name = "Found too";
    ASSERT_TRUE(cheat::add_cheat(state, directory, title_id, added, mem, {}));

    const auto file = cheat::snapshot(state);
    ASSERT_EQ(file.cheats.size(), 3u);
    EXPECT_EQ(file.cheats[0].info.version, "1.33");
    for (const size_t i : { 1, 2 }) {
        EXPECT_TRUE(file.cheats[i].enabled);
        EXPECT_EQ(file.cheats[i].info.version, "1.00");
        EXPECT_EQ(file.cheats[i].info.nid, 0x22222222u);
    }

    // The second one is below the comments of the first already.
    std::ifstream stream(path.c_str(), std::ios::binary);
    const std::string saved{ std::istreambuf_iterator<char>(stream), {} };
    const std::string code = cheat::format_code_line(added.lines[0]);
    EXPECT_EQ(saved, other + "\n# Version: 1.00\n# NID: 0x22222222\n_V0 Found\n" + code + "\n_V0 Found too\n" + code + "\n");
}

TEST_F(CheatTest, an_added_cheat_goes_before_the_ones_without_codes) {
    const std::string other = "# Version: 1.33\n_V0 Other\n$0200 81000000 00000001\n";
    const std::string empty = "\n_V0 Empty\n\n_V0 Broken\n$0200 BADHEX 00000001\n";
    const auto path = write_file(title_id, other + empty);
    cheat::set_executable(state, "01.00", std::nullopt);
    ASSERT_TRUE(cheat::load(state, directory, title_id));

    cheat::Cheat added;
    added.name = "Found";
    added.lines.push_back(cheat::make_write_code(at(0), cheat::SearchType::u32, 2));
    ASSERT_TRUE(cheat::add_cheat(state, directory, title_id, added, mem, {}));

    const auto file = cheat::snapshot(state);
    ASSERT_EQ(file.cheats.size(), 2u);
    EXPECT_EQ(file.cheats[1].name, "Found");
    EXPECT_EQ(file.cheats[1].info.version, "1.00");

    std::ifstream stream(path.c_str(), std::ios::binary);
    const std::string saved{ std::istreambuf_iterator<char>(stream), {} };
    EXPECT_EQ(saved, other + "\n# Version: 1.00\n_V0 Found\n" + cheat::format_code_line(added.lines[0]) + "\n" + empty);
}

TEST_F(CheatTest, editing_another_game_of_a_database_reloads_the_loaded_one) {
    const std::string loaded = "_S PCSA00001\n_V0 Mine\n$0200 81000000 00000001\n";
    const auto path = write_named("cheat.db", "_S PCSA00002\n_V0 B1\n$0200 81000000 00000001\n_V0 B2\n$0200 81000000 00000001\n" + loaded);
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_cheat_enabled(state, 0, true, mem, {});

    // B2 is now where the cheat of the loaded game was.
    const std::string edited = "_S PCSA00002\n_V0 B1\n# 1\n# 2\n# 3\n$0200 81000000 00000001\n_V0 B2\n$0200 81000000 00000001\n";
    write_named("cheat.db", edited + loaded);
    EXPECT_FALSE(cheat::save(state));

    EXPECT_FALSE(cheat::reload_edited_file(state, directory, directory / "PCSA00002.psv", std::nullopt, mem, {}));
    EXPECT_TRUE(cheat::reload_edited_file(state, directory, path, std::nullopt, mem, {}));
    EXPECT_EQ(cheat::loaded_title_id(state), title_id);
    EXPECT_TRUE(cheat::save(state));

    std::ifstream stream(path.c_str(), std::ios::binary);
    const std::string saved{ std::istreambuf_iterator<char>(stream), {} };
    EXPECT_EQ(saved, edited + "_S PCSA00001\n_V1 Mine\n$0200 81000000 00000001\n");
}

TEST_F(CheatTest, a_newer_database_keeps_what_the_user_picked) {
    const std::string previous = "_S PCSA00001\n"
                                 "_V1 On\n$0200 81000000 00000001\n"
                                 "_V0 Off\n$0200 81000004 00000001\n"
                                 "_V0 Picked\n# Value: Amount = 10 (1..99)\n$0200 81000008 00000019\n"
                                 "_V0 Not picked\n# Value: Amount = 10 (1..99)\n$0200 8100000C 0000000A\n"
                                 "_V1 Mine\n$0200 81000010 00000001\n"
                                 "_S PCSA00002\n"
                                 "_V1 On\n$0200 81000000 00000001\n";
    const auto path = write_named("cheat.db", previous);

    // It tells the version now, turns on another cheat and has other defaults.
    const std::string database = "### Start ###\n"
                                 "_S PCSA00003\n"
                                 "_V0 On\n$0200 81000000 00000001\n"
                                 "_S PCSA00001\n"
                                 "# Version: 1.00\n"
                                 "_V{} On\n$0200 81000000 00000001\n"
                                 "_V{} Off\n$0200 81000004 00000001\n"
                                 "_V0 Picked\n# Value: Amount = 20 (1..99)\n$0200 81000008 000000{}\n"
                                 "_V0 Not picked\n# Value: Amount = 20 (1..99)\n$0200 8100000C 00000014\n"
                                 "_V1 New\n$0200 81000014 00000001\n";
    ASSERT_TRUE(cheat::update_database(path, fmt::format(fmt::runtime(database), 0, 1, "14")));

    const auto read = [](const fs::path &file) {
        std::ifstream stream(file.c_str(), std::ios::binary);
        return std::string{ std::istreambuf_iterator<char>(stream), {} };
    };
    EXPECT_EQ(read(path), fmt::format(fmt::runtime(database), 1, 0, "19"));
    EXPECT_EQ(read(directory / "cheat.db.bak"), previous);
    // The backup is not read as another database.
    EXPECT_TRUE(cheat::find_cheat_file(directory, "PCSA00002").empty());
}

TEST_F(CheatTest, only_a_database_replaces_the_current_one) {
    const auto path = directory / "cheats" / "cheat.db";
    EXPECT_EQ(cheat::count_database_games("<html>Not found</html>"), 0u);
    EXPECT_FALSE(cheat::update_database(path, "<html>Not found</html>"));
    EXPECT_FALSE(fs::exists(path));

    const std::string database = "_S PCSA00001\n_V0 First\n$0200 81000000 00000001\n_S PCSA00002\n_V0 Second\n$0200 81000000 00000001\n";
    EXPECT_EQ(cheat::count_database_games(database), 2u);
    ASSERT_TRUE(cheat::update_database(path, database));
    EXPECT_EQ(cheat::parse_cheat_file(path, "PCSA00002").cheats.size(), 1u);
    EXPECT_FALSE(fs::exists(directory / "cheats" / "cheat.db.bak"));
}

TEST_F(CheatTest, a_value_comment_makes_the_next_code_adjustable) {
    const auto path = write_file(title_id,
        "_V0 Experience x10\n"
        "$A200 81000000 00004770\n"
        "# Value: Multiplier = 10 (1..99)\n"
        "$A200 81000004 0000000A\n"
        "# Value: Speed = 1.5 (0.5..4, float)\n"
        "$0200 81000008 40000000\n"
        "# Value: Offset = -1 (-200..50)\n"
        "$0000 8100000C 000000FE\n");

    const auto file = cheat::parse_cheat_file(path, title_id);
    ASSERT_EQ(file.cheats.size(), 1u);
    const auto &cheat = file.cheats[0];
    EXPECT_EQ(cheat.lines.size(), 4u);
    EXPECT_TRUE(cheat.description.empty());
    ASSERT_EQ(cheat.values.size(), 3u);

    EXPECT_EQ(cheat.values[0].name, "Multiplier");
    EXPECT_EQ(cheat.values[0].minimum, 1);
    EXPECT_EQ(cheat.values[0].maximum, 99);
    EXPECT_EQ(cheat.values[0].bits, 10u);
    EXPECT_EQ(cheat.values[0].lines, std::vector<size_t>{ 1 });

    EXPECT_EQ(cheat.values[1].type, cheat::ValueType::float32);
    EXPECT_EQ(cheat::decode_value(cheat.values[1], cheat.values[1].bits), 2.0);
    EXPECT_EQ(cheat.values[1].default_bits, 0x3FC00000u);

    // The range is cut to what 8 bits hold.
    EXPECT_EQ(cheat.values[2].type, cheat::ValueType::signed_int);
    EXPECT_EQ(cheat.values[2].minimum, -128);
    EXPECT_EQ(cheat::decode_value(cheat.values[2], cheat.values[2].bits), -2.0);
    EXPECT_EQ(cheat::encode_value(cheat.values[2], -3), 0xFDu);
}

TEST_F(CheatTest, a_value_on_a_line_without_one_is_ignored) {
    const auto path = write_file(title_id,
        "_V0 Pointer\n"
        "# Value: Nothing = 1 (1..2)\n"
        "$3201 81000000 00000010\n"
        "# Value: Amount = 5 (1..9)\n"
        "$3300 00000000 00000005\n"
        "# Value: Bad = 1 (9..1)\n"
        "$0200 81000000 00000001\n"
        "# Value: No range = 1\n"
        "$0200 81000000 00000001\n"
        "# Value: Last = 1 (1..2)\n");

    const auto file = cheat::parse_cheat_file(path, title_id);
    ASSERT_EQ(file.cheats.size(), 1u);
    EXPECT_EQ(file.cheats[0].lines.size(), 4u);
    ASSERT_EQ(file.cheats[0].values.size(), 1u);
    EXPECT_EQ(file.cheats[0].values[0].name, "Amount");
    EXPECT_EQ(file.cheats[0].values[0].lines, std::vector<size_t>{ 1 });
}

TEST_F(CheatTest, values_of_the_same_name_change_together) {
    write_file(title_id,
        fmt::format("_V1 Linked\n"
                    "# Value: Amount = 1 (1..100)\n"
                    "$0200 {:08X} 00000001\n"
                    "# Value: Amount = 1 (1..100)\n"
                    "$A200 {:08X} 00000001\n",
            at(0), at(4)));
    write32(4, 0xE1A00000);
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_enabled(state, true, mem, {});
    cheat::apply(state, mem, {});
    EXPECT_EQ(read32(4), 1u);

    cheat::set_cheat_value(state, 0, 0, 7);
    cheat::apply(state, mem, {});
    EXPECT_EQ(read32(0), 7u);
    EXPECT_EQ(read32(4), 7u);

    // What the game had there comes back, not the value it was changed from.
    cheat::set_cheat_enabled(state, 0, false, mem, {});
    EXPECT_EQ(read32(4), 0xE1A00000u);
}

TEST_F(CheatTest, saving_rewrites_only_the_changed_values) {
    const auto path = write_file(title_id,
        "# Title: Test\r\n"
        "_V0 First\r\n"
        "  # Value: Amount = 10 (1..99)\r\n"
        "\t$0200  81000000   0000000a  # ten\r\n"
        "# Value: Other = 1 (1..99)\r\n"
        "$0200 81000004 1\r\n");

    ASSERT_TRUE(cheat::load(state, directory, title_id));
    ASSERT_EQ(cheat::snapshot(state).cheats[0].values.size(), 2u);
    cheat::set_cheat_value(state, 0, 0, 25);
    ASSERT_TRUE(cheat::save(state));
    EXPECT_EQ(cheat::snapshot(state).cheats[0].values[0].saved_bits[0], 25u);

    std::ifstream stream(path.c_str(), std::ios::binary);
    const std::string saved{ std::istreambuf_iterator<char>(stream), {} };
    EXPECT_EQ(saved,
        "# Title: Test\r\n"
        "_V0 First\r\n"
        "  # Value: Amount = 10 (1..99)\r\n"
        "\t$0200  81000000   00000019  # ten\r\n"
        "# Value: Other = 1 (1..99)\r\n"
        "$0200 81000004 1\r\n");
}

TEST_F(CheatTest, a_value_is_saved_to_each_line_that_differs_from_it) {
    const std::string contents = "_V0 First\n# Value: Amount = 1 (1..99)\n$0200 81000000 00000001\n# Value: Amount\n$0200 81000004 0000000{}\n";
    const auto path = write_file(title_id, fmt::format(fmt::runtime(contents), 2));
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    const auto lines = [&] {
        const auto file = cheat::parse_cheat_file(path, title_id);
        return std::pair{ file.cheats[0].lines[0].second, file.cheats[0].lines[1].second };
    };

    const auto is_default = [&] {
        const auto file = cheat::snapshot(state);
        return cheat::is_value_default(file.cheats[0], file.cheats[0].values[0]);
    };

    // Nothing was picked.
    ASSERT_TRUE(cheat::save(state));
    EXPECT_EQ(lines(), std::pair(1u, 2u));
    EXPECT_FALSE(is_default());

    cheat::set_cheat_value(state, 0, 0, 7);
    cheat::set_cheat_value(state, 0, 0, 1);
    ASSERT_TRUE(cheat::save(state));
    EXPECT_EQ(lines(), std::pair(1u, 1u));
    EXPECT_TRUE(is_default());
}

TEST_F(CheatTest, a_float_value_stays_finite) {
    write_file(title_id,
        "_V0 First\n"
        "# Value: Wide = 1e300 (-1e300..1e300, float)\n"
        "$0200 81000000 3F800000\n"
        "# Value: Beyond = 1e300 (1e299..1e300, float)\n"
        "$0200 81000004 3F800000\n");
    ASSERT_TRUE(cheat::load(state, directory, title_id));

    const auto file = cheat::snapshot(state);
    ASSERT_EQ(file.cheats[0].values.size(), 1u);
    const auto &value = file.cheats[0].values[0];
    EXPECT_EQ(value.default_bits, std::bit_cast<uint32_t>(std::numeric_limits<float>::max()));
    EXPECT_EQ(cheat::encode_value(value, -1e300), std::bit_cast<uint32_t>(std::numeric_limits<float>::lowest()));
}

TEST_F(CheatTest, a_cheat_that_moved_to_another_game_is_left_alone) {
    const std::string first = "_S PCSA00001\n_V0 Same\n# Value: Amount = 1 (1..99)\n$0200 81000000 00000001\n";
    const std::string second = "_S PCSA00002\n_V0 Same\n# Value: Amount = 1 (1..99)\n$0200 81000000 00000002\n";
    const auto path = write_file("cheat", first + second);
    auto file = cheat::parse_cheat_file(path, "PCSA00001");
    ASSERT_EQ(file.cheats.size(), 1u);
    const auto text = cheat::read_cheat_text(file, file.cheats[0]);
    ASSERT_TRUE(text);
    const auto contents = [&] {
        std::ifstream stream(path.c_str(), std::ios::binary);
        return std::string{ std::istreambuf_iterator<char>(stream), {} };
    };

    cheat::set_value_bits(file.cheats[0], 0, 7);
    write_file("cheat", second + first);
    EXPECT_FALSE(cheat::save_cheat_file(file));
    EXPECT_FALSE(cheat::read_cheat_text(file, file.cheats[0]));
    EXPECT_FALSE(cheat::replace_cheat_text(file, file.cheats[0], *text, "_V0 Other\n"));
    EXPECT_EQ(contents(), second + first);

    write_file("cheat", first + second);
    EXPECT_TRUE(cheat::save_cheat_file(file));
    EXPECT_EQ(cheat::parse_cheat_file(path, "PCSA00001").cheats[0].lines[0].second, 7u);
    EXPECT_EQ(cheat::parse_cheat_file(path, "PCSA00002").cheats[0].lines[0].second, 2u);
}

TEST_F(CheatTest, a_code_line_holds_a_single_value) {
    write_file(title_id, "_V0 First\n# Value: Amount = 1 (1..99)\n# Value: Alias = 1 (1..99)\n$0200 81000000 00000001\n# Value: Alias = 1 (1..99)\n$0200 81000004 00000001\n");
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_cheat_value(state, 0, 0, 7);
    ASSERT_TRUE(cheat::reload_keeping_changes(state, directory, title_id, mem, {}));

    const auto file = cheat::snapshot(state);
    ASSERT_EQ(file.cheats[0].values.size(), 2u);
    EXPECT_EQ(file.cheats[0].values[0].lines, std::vector<size_t>{ 0 });
    EXPECT_EQ(file.cheats[0].values[1].lines, std::vector<size_t>{ 1 });
    EXPECT_EQ(file.cheats[0].lines[0].second, 7u);
    EXPECT_EQ(file.cheats[0].lines[1].second, 1u);
}

TEST_F(CheatTest, the_values_of_an_edited_cheat_are_those_of_the_file) {
    const std::string contents = "_V0 First\n# Value: Amount = 10 (1..99)\n$0200 81000000 000000{}\n_V0 Second\n# Value: Amount = 10 (1..99)\n$0200 81000004 0000000A\n";
    const auto path = write_file(title_id, fmt::format(fmt::runtime(contents), "0A"));
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_cheat_value(state, 0, 0, 25);
    cheat::set_cheat_value(state, 1, 0, 25);

    write_file(title_id, fmt::format(fmt::runtime(contents), "14"));
    ASSERT_TRUE(cheat::reload_edited_file(state, directory, path, 0, mem, {}));
    const auto file = cheat::snapshot(state);
    EXPECT_EQ(file.cheats[0].lines[0].second, 20u);
    EXPECT_EQ(file.cheats[1].lines[0].second, 25u);
}

TEST_F(CheatTest, a_value_is_not_saved_over_another_code) {
    write_file(title_id, "_V0 First\n# Value: Amount = 10 (1..99)\n$0200 81000000 0000000A\n");
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_cheat_value(state, 0, 0, 25);

    write_file(title_id, "_V0 First\n# Value: Amount = 10 (1..99)\n$0200 81000008 0000000A\n");
    EXPECT_FALSE(cheat::save(state));
}

TEST_F(CheatTest, reloading_keeps_the_unsaved_changes) {
    write_file(title_id, "_V0 First\n# Value: Amount = 10 (1..99)\n$0200 81000000 0000000A\n_V1 Second\n$0200 81000004 00000001\n");
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_cheat_value(state, 0, 0, 25);
    cheat::set_cheat_enabled(state, 1, false, mem, {});

    write_file(title_id, "_V0 New\n$0200 81000008 00000001\n_V0 First\n# Value: Amount = 10 (1..20)\n$0200 81000000 0000000A\n_V1 Second\n$0200 81000004 00000001\n");
    ASSERT_TRUE(cheat::reload_keeping_changes(state, directory, title_id, mem, {}));

    const auto file = cheat::snapshot(state);
    ASSERT_EQ(file.cheats.size(), 3u);
    EXPECT_EQ(file.cheats[1].lines[0].second, 20u);
    EXPECT_EQ(file.cheats[1].values[0].saved_bits[0], 10u);
    EXPECT_FALSE(file.cheats[2].enabled);
}

TEST_F(CheatTest, a_removed_cheat_does_not_turn_on_another_one_of_the_same_name) {
    const std::string first = "# --- Version: 1.00 ---\n_V0 HP\n$0200 81000000 00000001\n";
    const std::string second = "# --- Version: 1.33 ---\n_V0 HP\n$0200 81000004 00000001\n";
    write_file(title_id, first + second);
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_cheat_enabled(state, 0, true, mem, {});

    write_file(title_id, second);
    ASSERT_TRUE(cheat::reload_keeping_changes(state, directory, title_id, mem, {}));
    EXPECT_FALSE(cheat::snapshot(state).cheats[0].enabled);

    // Nothing but the codes tells two cheats of one version apart.
    write_file(title_id, "_V0 HP\n$0200 81000000 00000001\n_V0 HP\n$0200 81000004 00000001\n");
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_cheat_enabled(state, 0, true, mem, {});

    write_file(title_id, "_V0 New\n$0200 81000000 00000001\n_V0 HP\n$0200 81000004 00000001\n");
    ASSERT_TRUE(cheat::reload_keeping_changes(state, directory, title_id, mem, {}));
    const auto file = cheat::snapshot(state);
    EXPECT_FALSE(file.cheats[0].enabled);
    EXPECT_FALSE(file.cheats[1].enabled);
}

TEST_F(CheatTest, an_edited_or_added_cheat_keeps_the_toggles) {
    write_file(title_id, "_V0 HP\n$0200 81000000 00000001\n");
    ASSERT_TRUE(cheat::load(state, directory, title_id));
    cheat::set_cheat_enabled(state, 0, true, mem, {});

    write_file(title_id, "_V0 HP\n$0200 81000000 00000002\n");
    ASSERT_TRUE(cheat::reload_keeping_changes(state, directory, title_id, mem, {}));
    EXPECT_TRUE(cheat::snapshot(state).cheats[0].enabled);

    write_file(title_id, "_V0 HP\n$0200 81000008 00000001\n_V0 HP\n$0200 81000000 00000002\n");
    ASSERT_TRUE(cheat::reload_keeping_changes(state, directory, title_id, mem, {}));
    EXPECT_FALSE(cheat::snapshot(state).cheats[0].enabled);
    EXPECT_TRUE(cheat::snapshot(state).cheats[1].enabled);
}

TEST_F(CheatTest, a_marker_changed_in_the_file_wins_over_an_untouched_toggle) {
    write_file(title_id, "_V0 First\n$0200 81000000 00000001\n_V1 Second\n$0200 81000004 00000001\n");
    ASSERT_TRUE(cheat::load(state, directory, title_id));

    write_file(title_id, "_V1 First\n$0200 81000000 00000001\n_V0 Second\n$0200 81000004 00000001\n");
    ASSERT_TRUE(cheat::reload_keeping_changes(state, directory, title_id, mem, {}));
    EXPECT_TRUE(cheat::snapshot(state).cheats[0].enabled);
    EXPECT_FALSE(cheat::snapshot(state).cheats[1].enabled);
}

TEST_F(CheatTest, comments_describe_the_cheats_below_them) {
    const auto path = write_file(title_id,
        "# Title: Test Game\n"
        "# Region: US\n"
        "# Version:1.00\n"
        "# NID: 0x1234ABCD\n"
        "# Code Author: somebody\n"
        "\n"
        "_V0 First\n"
        "# Does something.\n"
        "# Details: Hold L.\n"
        "$0200 81000000 00000001\n"
        "\n"
        "# --- Version: 1.03 / Code Author: another ---\n"
        "_V0 Second\n"
        "$0200 81000000 00000001\n");

    const auto file = cheat::parse_cheat_file(path, title_id);
    ASSERT_EQ(file.cheats.size(), 2u);
    EXPECT_EQ(file.cheats[0].description, "Does something.\nHold L.");
    EXPECT_EQ(file.cheats[0].info.title, "Test Game");
    EXPECT_EQ(file.cheats[0].info.region, "US");
    EXPECT_EQ(file.cheats[0].info.version, "1.00");
    EXPECT_EQ(file.cheats[0].info.nid, 0x1234ABCDu);
    EXPECT_EQ(file.cheats[0].info.author, "somebody");

    EXPECT_TRUE(file.cheats[1].description.empty());
    EXPECT_EQ(file.cheats[1].info.version, "1.03");
    EXPECT_FALSE(file.cheats[1].info.nid.has_value());
    EXPECT_EQ(file.cheats[1].info.author, "another");
    EXPECT_EQ(file.cheats[1].info.region, "US");
}

TEST_F(CheatTest, a_database_describes_the_cheats_of_each_section) {
    const auto path = write_named("cheat.db",
        "########################################\n"
        ">>>Start Of VitaCheat Database (v0.1)<<<\n"
        "########################################\n"
        "_S PCSA00001\n"
        "# Title: First Game\n"
        "# Region: US\n"
        "# Version: 1.02\n"
        "# NID: 0x1234ABCD\n"
        "# Code Author: somebody\n"
        "_V0 Mine\n"
        "# Value: Multiplier = 10 (1..99)\n"
        "$0200 81000000 0000000A\n"
        "\n"
        "_S PCSA00002\n"
        "# Title: Second Game\n"
        "_V0 Other\n"
        "$0200 81000004 0000000B\n");

    const auto mine = cheat::parse_cheat_file(path, title_id);
    ASSERT_EQ(mine.cheats.size(), 1u);
    EXPECT_EQ(mine.cheats[0].info.region, "US");
    EXPECT_EQ(mine.cheats[0].info.version, "1.02");
    EXPECT_EQ(mine.cheats[0].info.nid, 0x1234ABCDu);
    EXPECT_EQ(mine.cheats[0].info.author, "somebody");
    EXPECT_EQ(mine.cheats[0].values.size(), 1u);

    // Nothing of a section describes the game of the next one.
    const auto other = cheat::parse_cheat_file(path, "PCSA00002");
    ASSERT_EQ(other.cheats.size(), 1u);
    EXPECT_TRUE(other.cheats[0].info.region.empty());
    EXPECT_TRUE(other.cheats[0].info.version.empty());
    EXPECT_FALSE(other.cheats[0].info.nid.has_value());
    EXPECT_TRUE(other.cheats[0].info.author.empty());

    write_named("PCSA00003.psv", "# Title: Third Game\n_V0 Cheat\n$0200 81000000 0000000A\n");
    const auto games = cheat::list_cheat_games(directory);
    ASSERT_EQ(games.size(), 3u);
    EXPECT_EQ(games[0].name, "First Game");
    EXPECT_EQ(games[1].name, "Second Game");
    EXPECT_EQ(games[2].name, "Third Game");
}

TEST(CheatCompatibilityTest, compares_the_nid_then_the_version) {
    using cheat::Compatibility;
    const auto check = [](const std::string &version, const std::string &app_version) {
        return cheat::check_compatibility({ .version = version }, app_version, std::nullopt);
    };

    EXPECT_EQ(check("1.00", "01.00"), Compatibility::match);
    EXPECT_EQ(check("1.0", "01.00"), Compatibility::match);
    EXPECT_EQ(check("1.00", "01.03"), Compatibility::version_mismatch);
    EXPECT_EQ(check("1.00 / 1.03", "01.03"), Compatibility::match);
    EXPECT_EQ(check("1.00, 1.20", "01.03"), Compatibility::version_mismatch);
    EXPECT_EQ(check("Unknown", "01.03"), Compatibility::unknown);
    EXPECT_EQ(check("1.00+", "01.03"), Compatibility::unknown);
    EXPECT_EQ(check("", "01.03"), Compatibility::unknown);
    EXPECT_EQ(check("1.00", ""), Compatibility::unknown);

    const cheat::CheatInfo info{ .version = "1.00", .nid = 0x1234 };
    EXPECT_EQ(cheat::check_compatibility(info, "01.03", 0x1234), Compatibility::match);
    EXPECT_EQ(cheat::check_compatibility(info, "01.00", 0x5678), Compatibility::nid_mismatch);
    EXPECT_EQ(cheat::check_compatibility(info, "01.03", std::nullopt), Compatibility::version_mismatch);
}

TEST_F(CheatTest, the_text_of_one_cheat_can_be_replaced) {
    const auto path = write_file(title_id,
        "# Header\r\n"
        "_V0 First\r\n"
        "$0200 81000000 00000001\r\n"
        "\r\n"
        "_V0 Second\r\n"
        "# Comment\r\n"
        "$0200 81000004 00000001\r\n"
        "\r\n"
        "_V0 Third\r\n"
        "$0200 81000008 00000001\r\n");

    const auto file = cheat::parse_cheat_file(path, title_id);
    const auto text = cheat::read_cheat_text(file, file.cheats[1]);
    ASSERT_TRUE(text.has_value());
    EXPECT_EQ(*text, "_V0 Second\n# Comment\n$0200 81000004 00000001\n");

    ASSERT_TRUE(cheat::replace_cheat_text(file, file.cheats[1], *text, "_V1 Second\n$0200 81000004 00000002"));
    std::ifstream stream(path.c_str(), std::ios::binary);
    const std::string saved{ std::istreambuf_iterator<char>(stream), {} };
    EXPECT_EQ(saved,
        "# Header\r\n"
        "_V0 First\r\n"
        "$0200 81000000 00000001\r\n"
        "\r\n"
        "_V1 Second\r\n"
        "$0200 81000004 00000002\r\n"
        "\r\n"
        "_V0 Third\r\n"
        "$0200 81000008 00000001\r\n");

    // The lines are not where they were read from any more.
    EXPECT_FALSE(cheat::replace_cheat_text(file, file.cheats[1], *text, "_V0 Second\n"));
}

TEST_F(CheatTest, the_text_of_a_cheat_includes_its_malformed_last_line) {
    const std::string cheat = "_V0 First\n$0200 81000000 00000001\n$0200 81000004 BADHEX\n";
    const auto path = write_file(title_id, cheat + "\n_V0 Second\n$0200 81000008 00000001\n");
    const auto file = cheat::parse_cheat_file(path, title_id);
    EXPECT_TRUE(file.cheats[0].broken);
    EXPECT_EQ(cheat::read_cheat_text(file, file.cheats[0]), cheat);
}

TEST_F(CheatTest, the_text_of_another_cheat_is_not_mistaken_for_it) {
    const std::string first = "_V0 First\n# Value: Amount = 10 (1..99)\n$0200 81000000 0000000A\n";
    const std::string second = "_V0 Second\n# Comment\n$0200 81000004 00000001\n";
    const auto path = write_file(title_id, first + second);
    auto file = cheat::parse_cheat_file(path, title_id);

    // A value that is not saved yet and a marker are not a reason to refuse.
    cheat::set_value_bits(file.cheats[0], 0, 25);
    file.cheats[0].enabled = true;
    EXPECT_EQ(cheat::read_cheat_text(file, file.cheats[0]), first);

    write_file(title_id, second + first);
    EXPECT_FALSE(cheat::read_cheat_text(file, file.cheats[0]).has_value());

    write_file(title_id, "_V0 First\n# Value: Amount = 10 (1..99)\n$0200 81000008 0000000A\n" + second);
    EXPECT_FALSE(cheat::read_cheat_text(file, file.cheats[0]).has_value());
}

TEST_F(CheatTest, search_narrows_down_to_the_value_that_changed) {
    write32(0x10, 0x13572468);
    write32(0x20, 0x13572468);

    cheat::MemorySearch search;
    search.new_search(mem, cheat::SearchType::u32, 0x13572468);
    const auto &found = search.results();
    EXPECT_NE(std::ranges::find(found, at(0x10)), found.end());
    EXPECT_NE(std::ranges::find(found, at(0x20)), found.end());

    write32(0x20, 7);
    search.filter(mem, 7);
    ASSERT_EQ(search.results().size(), 1u);
    EXPECT_EQ(search.results()[0], at(0x20));

    ASSERT_TRUE(cheat::write_search_value(mem, at(0x20), cheat::SearchType::u32, 99));
    EXPECT_EQ(cheat::read_search_value(mem, at(0x20), cheat::SearchType::u32), 99u);
}

TEST_F(CheatTest, search_values_refuse_the_null_page) {
    EXPECT_FALSE(cheat::read_search_value(mem, 0x10, cheat::SearchType::u32));
    EXPECT_FALSE(cheat::write_search_value(mem, 0x10, cheat::SearchType::u32, 1));
}

TEST_F(CheatTest, search_values_parse_as_the_picked_type) {
    EXPECT_EQ(cheat::parse_search_value("-1", cheat::SearchType::s16), 0xFFFFu);
    EXPECT_EQ(cheat::parse_search_value("0xFF", cheat::SearchType::u8), 0xFFu);
    EXPECT_FALSE(cheat::parse_search_value("256", cheat::SearchType::u8));
    EXPECT_FALSE(cheat::parse_search_value("12abc", cheat::SearchType::s32));
    EXPECT_EQ(cheat::parse_search_value("1.5", cheat::SearchType::f32), 0x3FC00000u);
    EXPECT_EQ(cheat::format_search_value(0xFFFFu, cheat::SearchType::s16), "-1");
}

TEST_F(CheatTest, float_search_tolerates_rounding) {
    *Ptr<float>(at(0x30)).get(mem) = 3.14159274f;

    cheat::MemorySearch search;
    search.new_search(mem, cheat::SearchType::f32, *cheat::parse_search_value("3.14159", cheat::SearchType::f32));
    EXPECT_NE(std::ranges::find(search.results(), at(0x30)), search.results().end());
}

TEST(MemorySearchTest, search_finds_nothing_with_no_memory) {
    MemState no_memory;
    cheat::MemorySearch search;
    search.new_search(no_memory, cheat::SearchType::u32, 0);
    EXPECT_TRUE(search.results().empty());
    uint32_t value = 0;
    EXPECT_FALSE(read_guest(no_memory, &value, 0x81000000, sizeof(value)));
    EXPECT_FALSE(write_guest(no_memory, 0x81000000, &value, sizeof(value)));
}

TEST_F(CheatTest, search_skips_the_pages_unmapped_from_the_guest) {
    const Address block = alloc(mem, scratch_size, "unmapped");
    ASSERT_NE(block, 0u);
    *Ptr<uint32_t>(block).get(mem) = 0x13572468;
    unmap_from_guest(mem, block, scratch_size);
    write32(0x10, 0x13572468);

    cheat::MemorySearch search;
    search.new_search(mem, cheat::SearchType::u32, 0x13572468);
    ASSERT_EQ(search.results().size(), 1u);
    EXPECT_EQ(search.results()[0], at(0x10));
}

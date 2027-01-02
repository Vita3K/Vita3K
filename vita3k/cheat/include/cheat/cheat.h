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

#include <util/fs.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// FinalCheat / VitaCheat `*.psv` cheat database format, described in cheat/README.md.
namespace cheat {

// Code type identifier, the first hexadecimal digit of the `$XXXX` control word.
enum class CodeType : uint8_t {
    write = 0x0, //!< `$0X00 <address> <value>`
    pointer_write = 0x3, //!< `$3X<level> <address> <offset>` ... `$33XX <offset> <value>`
    compression = 0x4, //!< `$4X01 <address> <value>` + `$<count> <address gap> <value gap>`
    mov = 0x5, //!< `$5X00 <destination> <source>`
    pointer_compression = 0x7, //!< a `$3` block plus the count and gaps of a `$4` code
    pointer_mov = 0x8, //!< `$8X<level> ... $88XX` (destination) then `$8<4|5|6><level> ... $89XX` (source)
    arm_write = 0xA, //!< `$AX00 <address> <instruction>`, restored when the cheat is turned off
    relative_base = 0xB, //!< `$B2<module> 0000000<segment> 00000000`
    button_pad = 0xC, //!< `$C2<lines> <pad type> <button mask>`
    condition = 0xD, //!< `$DX<lines> <address> <value>`
};

// Value width used by most code types, the second hexadecimal digit of the control word.
enum class CodeWidth : uint8_t {
    bits8 = 0,
    bits16 = 1,
    bits32 = 2,
};

// One `$XXXX AAAAAAAA BBBBBBBB` line.
struct CodeLine {
    uint16_t control = 0;
    uint32_t first = 0;
    uint32_t second = 0;

    CodeType type() const {
        return static_cast<CodeType>(control >> 12);
    }
    // Second digit: value width for most types, operator for conditions, direction for pointer MOV.
    uint8_t op() const {
        return (control >> 8) & 0xF;
    }
    // Last two digits: related line count, pointer level or block terminator depending on the type.
    uint8_t param() const {
        return control & 0xFF;
    }
};

// Guest memory saved before an ARM write ($A) patched it, to restore it when the cheat goes off.
struct SavedMemory {
    uint32_t address = 0;
    std::vector<uint8_t> bytes;
};

enum class ValueType : uint8_t {
    unsigned_int,
    signed_int,
    float32,
};

// A `# Value:` comment, it lets the user pick the value of the code line right below it.
struct CheatValue {
    std::string name;
    ValueType type = ValueType::unsigned_int;
    CodeWidth width = CodeWidth::bits32;
    double minimum = 0;
    double maximum = 0;
    uint32_t default_bits = 0;
    uint32_t bits = 0;
    // Values of the same name within a cheat are one value, written to all of these lines.
    std::vector<size_t> lines;
    // What the file holds for each of `lines`, which may not be the same. The lines differ from it until saved.
    std::vector<uint32_t> saved_bits;
};

// What the `# Key: value` comments above a cheat say about it, every field may be empty.
struct CheatInfo {
    std::string title;
    std::string author;
    std::string region;
    std::string version;
    // Of the main executable, the same as the NID attribute of a patch.
    std::optional<uint32_t> nid;
    std::string notes;
};

// Whether a cheat was written for the executable of the game it is listed for.
enum class Compatibility : uint8_t {
    unknown,
    match,
    version_mismatch,
    nid_mismatch,
};

struct Cheat {
    std::string name;
    // Comments between the name of the cheat and its first code.
    std::string description;
    CheatInfo info;
    // `_V1`: the cheat is turned on automatically when the game boots.
    bool enabled_on_boot = false;
    bool enabled = false;
    std::vector<CodeLine> lines;
    // Line of the file each entry of `lines` comes from, empty for a cheat that is not in a file yet.
    std::vector<size_t> code_line_numbers;
    std::vector<CheatValue> values;
    bool broken = false;
    std::vector<SavedMemory> saved_memory;
    size_t line_number = 0;
    // Its last code, which `code_line_numbers` leaves out when it is malformed.
    size_t last_line_number = 0;
};

struct CheatFile {
    fs::path path;
    std::string title_id;
    // First comment line of the file, usually `# <title id> <game name>`.
    std::string header;
    std::vector<Cheat> cheats;
};

// A game the cheats folder holds cheats for, `path` is what find_cheat_file() picks for it.
struct CheatGame {
    std::string title_id;
    // From the `_S` line or the first comment of the file, empty when neither names the game.
    std::string name;
    fs::path path;
};

fs::path find_cheat_file(const fs::path &cheats_dir, const std::string &title_id);

std::vector<CheatGame> list_cheat_games(const fs::path &cheats_dir);

// Parse a cheat file. A malformed line marks its cheat as broken, it never aborts the parsing.
CheatFile parse_cheat_file(const fs::path &path, const std::string &title_id);

// Rewrite only the `_V0`/`_V1` markers and the changed values of `file`, so that they are the same at next boot.
bool save_cheat_file(const CheatFile &file);

// The database of every game that vita3k-patches publishes, and what it is called in the cheats folder.
inline constexpr const char *DATABASE_URL = "https://github.com/Vita3K/vita3k-patches/releases/download/latest/cheat.db";
inline constexpr const char *DATABASE_NAME = "cheat.db";

// How many games a database has cheats for, 0 when `contents` is something else.
size_t count_database_games(const std::string &contents);

// Replace the database `path` by `contents`, which keeps the cheats that are on and the values picked.
// What was there stays next to it as a `.bak` file, since anything else the user changed is not in the new one.
bool update_database(const fs::path &path, const std::string &contents);

// Bits of `number` stored as the type of `value`, kept between its minimum and maximum.
uint32_t encode_value(const CheatValue &value, double number);
double decode_value(const CheatValue &value, uint32_t bits);

// Change a value of `cheat` along with the code lines that hold it.
void set_value_bits(Cheat &cheat, size_t value_index, uint32_t bits);

// Whether `value` of `cheat` is not what the file holds.
bool is_value_changed(const Cheat &cheat, const CheatValue &value);

// Whether all the lines of `value` of `cheat` hold its default.
bool is_value_default(const Cheat &cheat, const CheatValue &value);

// Put the values of `cheat` back to what the file holds.
void discard_value_changes(Cheat &cheat);

// Carry what the user toggled and picked since `before` was read over to `after`.
// Cheats are matched by name, version and NID, the ones that share all of them by their codes. The same codes also do
// for a version or a NID that only one of the two has.
void keep_unsaved_changes(const std::vector<Cheat> &before, std::vector<Cheat> &after);

// The NID settles it when both sides have one, the version only counts otherwise.
Compatibility check_compatibility(const CheatInfo &info, const std::string &app_version, std::optional<uint32_t> nid);

// Text of `cheat` in its file, from the `_V` line to its last code. Empty when the file changed since it was parsed.
std::optional<std::string> read_cheat_text(const CheatFile &file, const Cheat &cheat);

// Replace what read_cheat_text() returned, the rest of the file is left as it is.
bool replace_cheat_text(const CheatFile &file, const Cheat &cheat, const std::string &previous, const std::string &text);

// Add `cheat` after the other cheats of `title_id` in `path`, creating the file when it is missing.
// Its version and NID are written along when those of the cheats above it are others.
bool append_cheat(const fs::path &path, const std::string &title_id, const Cheat &cheat);

std::string format_code_line(const CodeLine &code);

// Further lines a pointer code follows, each adds one offset.
size_t pointer_block_lines(const CodeLine &head);

// Lines the code at `index` spans, 0 past the end. A code cut short still returns what it should span.
size_t code_line_count(const std::vector<CodeLine> &lines, size_t index);

} // namespace cheat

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

#include <cheat/cheat.h>

#include <util/log.h>
#include <util/string_utils.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <fstream>
#include <limits>
#include <locale>
#include <map>
#include <optional>
#include <sstream>
#include <utility>

namespace cheat {

namespace {

constexpr std::string_view utf8_bom = "\xEF\xBB\xBF";

std::string clean_line(std::string_view line) {
    if (line.starts_with(utf8_bom))
        line.remove_prefix(utf8_bom.size());

    return string_utils::trim_copy(line);
}

bool is_comment(std::string_view line) {
    return line.starts_with('#') || line.starts_with(';') || line.starts_with("//");
}

// `_S <title id>` opens the section of one game inside a combined database.
bool is_section_declaration(std::string_view line) {
    return (line.size() > 2) && (line[0] == '_') && ((line[1] == 'S') || (line[1] == 's'))
        && ((line[2] == ' ') || (line[2] == '\t'));
}

// Title id of a `_S` line, the rest of the line is a game name some databases add.
std::string section_title_id(std::string_view line) {
    const std::string rest = string_utils::trim_copy(line.substr(2));
    return string_utils::toupper(rest.substr(0, rest.find_first_of(" \t")));
}

// A cheat declaration is `_V0 <name>` (off) or `_V1 <name>` (on when the game boots).
bool is_cheat_declaration(std::string_view line) {
    return line.size() >= 3 && line[0] == '_' && (line[1] == 'V' || line[1] == 'v')
        && (line[2] == '0' || line[2] == '1');
}

bool parse_hex(std::string_view token, uint32_t &value) {
    if (token.starts_with('$'))
        token.remove_prefix(1);
    else if (token.starts_with("0x") || token.starts_with("0X"))
        token.remove_prefix(2);

    if (token.empty() || token.size() > 8)
        return false;

    uint32_t result = 0;
    for (const char c : token) {
        uint32_t digit;
        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (c >= 'a' && c <= 'f')
            digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            digit = c - 'A' + 10;
        else
            return false;

        result = (result << 4) | digit;
    }

    value = result;
    return true;
}

// `$XXXX AAAAAAAA BBBBBBBB`
bool parse_code_line(const std::string &line, CodeLine &code) {
    std::istringstream stream(line);
    std::string control_token;
    std::string first_token;
    std::string second_token;
    if (!(stream >> control_token >> first_token >> second_token))
        return false;

    uint32_t control = 0;
    if (!parse_hex(control_token, control) || (control > 0xFFFF))
        return false;
    if (!parse_hex(first_token, code.first) || !parse_hex(second_token, code.second))
        return false;

    code.control = static_cast<uint16_t>(control);
    return true;
}

// `PCSA00147` and the like, as cheat files named after a game spell it.
bool is_title_id(std::string_view name) {
    return (name.size() == 9) && std::all_of(name.begin(), name.begin() + 4, [](char c) { return std::isalpha(static_cast<unsigned char>(c)); })
        && std::all_of(name.begin() + 4, name.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); });
}

// The game name of a `_S` line or a `# <title id> <name>` comment, without the title id.
std::string name_after_title_id(std::string_view text, const std::string &title_id) {
    std::string rest = string_utils::trim_copy(text);
    if (string_utils::toupper(rest.substr(0, title_id.size())) == title_id)
        rest = string_utils::trim_copy(std::string_view(rest).substr(title_id.size()));
    return rest;
}

std::string comment_text(std::string_view line) {
    return string_utils::trim_copy(line.substr(line.starts_with("//") ? 2 : 1));
}

// Splits `Key: value`, the key in upper case.
std::optional<std::pair<std::string, std::string>> parse_key_value(std::string_view text) {
    const auto colon = text.find(':');
    if (colon == std::string_view::npos)
        return std::nullopt;
    return std::pair{ string_utils::toupper(string_utils::trim_copy(text.substr(0, colon))), string_utils::trim_copy(text.substr(colon + 1)) };
}

// The game name of a comment, either `# Title: <name>` or `# <title id> <name>`.
std::string name_in_comment(std::string_view line, const std::string &title_id) {
    const std::string comment = comment_text(line);
    const auto entry = parse_key_value(comment);
    return (entry && (entry->first == "TITLE")) ? entry->second : name_after_title_id(comment, title_id);
}

// The metadata of a file, which a comment further down may replace for the cheats below it.
class InfoReader {
public:
    const CheatInfo &info() const {
        return m_info;
    }

    void clear() {
        m_info = {};
        m_used = false;
    }

    // Called for every cheat, what comes after it describes the next ones.
    void mark_used() {
        m_used = true;
    }

    void read_comment(const std::string &comment) {
        // `--- Version: 1.00 / Code Author: name ---` heads the cheats of another author in the same file.
        if (comment.starts_with("---")) {
            const auto begin = comment.find_first_not_of("- ");
            if (begin == std::string::npos)
                return;
            std::string_view text(comment);
            text = text.substr(begin, text.find_last_not_of("- ") - begin + 1);
            while (!text.empty()) {
                const auto separator = text.find(" / ");
                read_entry(text.substr(0, separator));
                text = (separator == std::string_view::npos) ? std::string_view{} : text.substr(separator + 3);
            }
            return;
        }

        read_entry(comment);
    }

private:
    void read_entry(std::string_view text) {
        const auto entry = parse_key_value(text);
        if (!entry || entry->second.empty())
            return;

        const auto &[key, value] = *entry;
        if ((key == "VERSION") || (key == "NID")) {
            // A version and a NID go together, the ones of the cheats above do not describe those below.
            if (m_used) {
                m_info.version.clear();
                m_info.nid.reset();
                m_used = false;
            }
            uint32_t nid = 0;
            if (key == "VERSION")
                m_info.version = value;
            else if (parse_hex(value, nid))
                m_info.nid = nid;
        } else if (key == "TITLE") {
            m_info.title = value;
        } else if (key == "REGION") {
            m_info.region = value;
        } else if ((key == "CODE AUTHOR") || (key == "AUTHOR")) {
            m_info.author = value;
        } else if ((key == "NOTE") || (key == "NOTES") || (key == "WARNING")) {
            if (!m_info.notes.empty())
                m_info.notes += '\n';
            m_info.notes += value;
        }
    }

    CheatInfo m_info;
    bool m_used = false;
};

std::optional<double> parse_number(const std::string &text) {
    std::istringstream stream(text);
    stream.imbue(std::locale::classic());
    double number = 0;
    if (!(stream >> number) || !std::isfinite(number) || !(stream >> std::ws).eof())
        return std::nullopt;
    return number;
}

double integer_limit(CodeWidth width) {
    switch (width) {
    case CodeWidth::bits8: return 0x100;
    case CodeWidth::bits16: return 0x10000;
    default: return 0x100000000;
    }
}

// What stands before the `=`, all of it when there is none.
std::string value_name(const std::string &text) {
    return string_utils::trim_copy(std::string_view(text).substr(0, text.rfind('=', text.rfind('('))));
}

// `<name> = <default> (<minimum>..<maximum>)`, with `, float` after the maximum for a float.
std::optional<CheatValue> parse_value(const std::string &text, CodeWidth width) {
    const auto open = text.rfind('(');
    const auto close = text.rfind(')');
    const auto equals = text.rfind('=', open);
    if ((open == std::string::npos) || (close == std::string::npos) || (close < open) || (equals == std::string::npos))
        return std::nullopt;

    CheatValue value;
    value.width = width;
    value.name = value_name(text);

    std::string range = text.substr(open + 1, close - open - 1);
    bool is_float = false;
    if (const auto comma = range.find(','); comma != std::string::npos) {
        if (string_utils::toupper(string_utils::trim_copy(std::string_view(range).substr(comma + 1))) != "FLOAT")
            return std::nullopt;
        is_float = true;
        range.resize(comma);
    }

    const auto dots = range.find("..");
    if (value.name.empty() || (dots == std::string::npos) || (is_float && (width != CodeWidth::bits32)))
        return std::nullopt;

    const auto minimum = parse_number(range.substr(0, dots));
    const auto maximum = parse_number(range.substr(dots + 2));
    const auto standard = parse_number(text.substr(equals + 1, open - equals - 1));
    if (!minimum || !maximum || !standard || (*minimum > *maximum))
        return std::nullopt;

    value.minimum = *minimum;
    value.maximum = *maximum;
    if (is_float) {
        value.type = ValueType::float32;
        constexpr double limit = std::numeric_limits<float>::max();
        value.minimum = std::max(value.minimum, -limit);
        value.maximum = std::min(value.maximum, limit);
    } else {
        value.type = (*minimum < 0) ? ValueType::signed_int : ValueType::unsigned_int;
        const double limit = integer_limit(width);
        value.minimum = std::max(std::ceil(value.minimum), (value.type == ValueType::signed_int) ? -limit / 2 : 0);
        value.maximum = std::min(std::floor(value.maximum), ((value.type == ValueType::signed_int) ? limit / 2 : limit) - 1);
    }
    if (value.minimum > value.maximum)
        return std::nullopt;
    value.default_bits = encode_value(value, *standard);

    return value;
}

// Width of what each line of a cheat writes or compares, none for a line that holds addresses or gaps.
std::vector<std::optional<CodeWidth>> value_widths(const std::vector<CodeLine> &lines) {
    std::vector<std::optional<CodeWidth>> widths(lines.size());
    for (size_t index = 0; index < lines.size(); index += std::max<size_t>(code_line_count(lines, index), 1)) {
        const CodeLine &line = lines[index];
        size_t target = index;
        uint8_t digit = line.op();
        switch (line.type()) {
        case CodeType::write:
        case CodeType::compression:
            break;
        case CodeType::pointer_write:
        case CodeType::pointer_compression:
            target += pointer_block_lines(line);
            break;
        case CodeType::arm_write:
            digit = (digit == 1) ? 1 : 2;
            break;
        case CodeType::condition:
            digit %= 3;
            break;
        default:
            continue;
        }
        if ((target < lines.size()) && (digit <= static_cast<uint8_t>(CodeWidth::bits32)))
            widths[target] = static_cast<CodeWidth>(digit);
    }
    return widths;
}

// A `# Value:` comment, and the code line it stands above.
struct PendingValue {
    std::string text;
    size_t line = 0;
    size_t line_number = 0;
};

void add_values(Cheat &cheat, const std::vector<PendingValue> &pending, const fs::path &path) {
    const auto widths = value_widths(cheat.lines);
    for (const auto &[text, line, line_number] : pending) {
        if ((line >= widths.size()) || !widths[line]) {
            LOG_WARN("Ignoring the value at line {} of cheat file {}, no code line that holds one follows it", line_number, path);
            continue;
        }

        // Two of them would undo each other.
        if (std::ranges::any_of(cheat.values, [line](const CheatValue &value) { return std::ranges::find(value.lines, line) != value.lines.end(); })) {
            LOG_WARN("Ignoring the value at line {} of cheat file {}, the code line below already holds another one", line_number, path);
            continue;
        }

        const uint32_t bits = cheat.lines[line].second;
        const auto same_name = [name = value_name(text)](const CheatValue &value) { return value.name == name; };
        if (const auto it = std::ranges::find_if(cheat.values, same_name); it != cheat.values.end()) {
            if (it->width == *widths[line]) {
                it->lines.push_back(line);
                it->saved_bits.push_back(bits);
            } else {
                LOG_WARN("Ignoring the value at line {} of cheat file {}, its width is not the one of the other lines", line_number, path);
            }
            continue;
        }

        auto value = parse_value(text, *widths[line]);
        if (!value) {
            LOG_WARN("Ignoring the malformed value at line {} of cheat file {}: {}", line_number, path, text);
            continue;
        }
        value->bits = bits;
        value->lines.push_back(line);
        value->saved_bits.push_back(bits);
        cheat.values.push_back(std::move(*value));
    }
}

// Every `<major>.<minor>` of a version field, which may list several.
std::vector<uint32_t> parse_versions(const std::string &text) {
    std::vector<uint32_t> versions;
    const auto is_digit = [&text](size_t i) { return (i < text.size()) && std::isdigit(static_cast<unsigned char>(text[i])); };
    for (size_t i = 0; i < text.size();) {
        if (!is_digit(i)) {
            ++i;
            continue;
        }

        uint32_t major = 0;
        for (; is_digit(i); ++i)
            major = std::min<uint32_t>(major * 10 + (text[i] - '0'), 999);
        if ((i >= text.size()) || (text[i] != '.') || !is_digit(i + 1))
            continue;

        // `1.0` and `1.2` are short for `1.00` and `1.20`.
        uint32_t minor = (text[i + 1] - '0') * 10;
        i += 2;
        if (is_digit(i))
            minor += text[i++] - '0';
        while (is_digit(i))
            ++i;
        versions.push_back(major * 100 + minor);
    }
    return versions;
}

// Replaces the last word of a raw code line, what surrounds it stays as it is.
bool replace_code_value(std::string &raw, const CodeLine &expected) {
    CodeLine code;
    if (!parse_code_line(clean_line(raw), code) || (code.control != expected.control) || (code.first != expected.first))
        return false;

    constexpr const char *blanks = " \t\r";
    size_t begin = raw.find('$');
    for (int word = 0; (word < 2) && (begin != std::string::npos); ++word)
        begin = raw.find_first_not_of(blanks, raw.find_first_of(blanks, begin));
    if (begin == std::string::npos)
        return false;

    const size_t end = std::min(raw.find_first_of(blanks, begin), raw.size());
    raw.replace(begin, end - begin, fmt::format("{:08X}", expected.second));
    return true;
}

bool is_database_name(const std::string &filename) {
    return filename.ends_with(".DB") || filename.ends_with(".TXT");
}

std::vector<std::string> read_lines(const fs::path &path) {
    std::vector<std::string> lines;
    std::ifstream stream(path.c_str(), std::ios::binary);
    std::string raw;
    while (std::getline(stream, raw))
        lines.push_back(std::move(raw));
    return lines;
}

// Written next to the file then renamed over it, so that a failed write never truncates the database.
bool write_lines(const fs::path &path, const std::vector<std::string> &lines) {
    fs::path temporary = path;
    temporary += ".tmp";
    {
        std::ofstream out(temporary.c_str(), std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            LOG_ERROR("Failed to open cheat file {} for writing", temporary);
            return false;
        }

        for (const auto &line : lines)
            out << line << '\n';

        out.close();
        if (out.fail()) {
            LOG_ERROR("Failed to write cheat file {}", temporary);
            std::error_code error;
            fs::remove(temporary, error);
            return false;
        }
    }

    std::error_code error;
    fs::rename(temporary, path, error);
    if (error) {
        LOG_ERROR("Failed to replace cheat file {}: {}", path, error.message());
        fs::remove(temporary, error);
        return false;
    }

    return true;
}

} // namespace

// True when `path` is a combined database holding a section for this game.
static bool has_section(const fs::path &path, const std::string &wanted) {
    std::ifstream stream(path.c_str());
    if (!stream.is_open())
        return false;

    std::string raw;
    while (std::getline(stream, raw)) {
        const std::string line = clean_line(raw);
        if (is_section_declaration(line) && (section_title_id(line) == wanted))
            return true;
    }

    return false;
}

fs::path find_cheat_file(const fs::path &cheats_dir, const std::string &title_id) {
    // Runs during boot, so a folder that cannot be read must mean "no cheats" rather than throw.
    std::error_code ec;
    if (title_id.empty() || !fs::is_directory(cheats_dir, ec))
        return {};

    const auto wanted = string_utils::toupper(title_id);
    std::vector<fs::path> databases;

    fs::directory_iterator it(cheats_dir, ec);
    for (; !ec && (it != fs::directory_iterator()); it.increment(ec)) {
        const fs::path &path = it->path();
        std::error_code status_ec;
        if (!fs::is_regular_file(path, status_ec))
            continue;

        const auto filename = string_utils::toupper(fs_utils::path_to_utf8(path.filename()));
        // The databases ship `<title id>.psv`, but plain `.txt` files are common too.
        if ((filename == wanted + ".PSV") || (filename == wanted + ".TXT"))
            return path;

        // `cheat.db` and the like hold every game in one file, keyed by `_S <title id>`.
        if (is_database_name(filename))
            databases.push_back(path);
    }
    if (ec)
        LOG_WARN("Failed to list cheat folder {}: {}", cheats_dir, ec.message());

    // Reading those is only worth it once no file is named after the title.
    for (const auto &database : databases) {
        if (has_section(database, wanted))
            return database;
    }

    return {};
}

std::vector<CheatGame> list_cheat_games(const fs::path &cheats_dir) {
    std::error_code ec;
    if (!fs::is_directory(cheats_dir, ec))
        return {};

    std::vector<fs::path> files;
    for (fs::directory_iterator it(cheats_dir, ec); !ec && (it != fs::directory_iterator()); it.increment(ec)) {
        std::error_code status_ec;
        if (fs::is_regular_file(it->path(), status_ec))
            files.push_back(it->path());
    }
    if (ec)
        LOG_WARN("Failed to list cheat folder {}: {}", cheats_dir, ec.message());

    std::map<std::string, CheatGame> games;

    // Same precedence as find_cheat_file(): a file named after the game first, then the first database.
    for (const auto &path : files) {
        const auto filename = string_utils::toupper(fs_utils::path_to_utf8(path.filename()));
        const auto stem = string_utils::toupper(fs_utils::path_to_utf8(path.stem()));
        if (!(filename.ends_with(".PSV") || filename.ends_with(".TXT")) || !is_title_id(stem))
            continue;

        CheatGame game{ .title_id = stem, .path = path };
        for (const auto &raw : read_lines(path)) {
            const std::string line = clean_line(raw);
            if (is_comment(line)) {
                game.name = name_in_comment(line, stem);
                break;
            }
            if (!line.empty())
                break;
        }
        games.emplace(stem, std::move(game));
    }

    for (const auto &path : files) {
        if (!is_database_name(string_utils::toupper(fs_utils::path_to_utf8(path.filename()))))
            continue;

        // The game of the section being read, unless another file wins for it.
        CheatGame *section = nullptr;
        for (const auto &raw : read_lines(path)) {
            const std::string line = clean_line(raw);
            if (!is_section_declaration(line)) {
                // Without a name on the `_S` line, the `# Title:` of the section gives it.
                if (section && section->name.empty() && is_comment(line)) {
                    const auto entry = parse_key_value(comment_text(line));
                    if (entry && (entry->first == "TITLE"))
                        section->name = entry->second;
                }
                continue;
            }

            section = nullptr;
            const auto title_id = section_title_id(line);
            if (!title_id.empty() && !games.contains(title_id))
                section = &games.emplace(title_id, CheatGame{ .title_id = title_id, .name = name_after_title_id(std::string_view(line).substr(2), title_id), .path = path }).first->second;
        }
    }

    std::vector<CheatGame> result;
    result.reserve(games.size());
    for (auto &[_, game] : games)
        result.push_back(std::move(game));
    return result;
}

static CheatFile parse_cheats(std::istream &stream, const fs::path &path, const std::string &title_id) {
    CheatFile file;
    file.path = path;
    file.title_id = title_id;

    std::optional<size_t> current;
    std::string raw;
    size_t line_number = 0;
    InfoReader info;
    std::vector<PendingValue> pending_values;
    const auto finish_cheat = [&] {
        if (current)
            add_values(file.cheats[*current], pending_values, path);
        current.reset();
        pending_values.clear();
    };
    const std::string wanted = string_utils::toupper(title_id);
    // A file without any `_S` line holds the cheats of a single game, so all of them count.
    bool in_section = true;
    while (std::getline(stream, raw)) {
        ++line_number;

        const std::string line = clean_line(raw);
        if (line.empty())
            continue;

        if (is_section_declaration(line)) {
            in_section = section_title_id(line) == wanted;
            finish_cheat();
            // Whatever came before the section belongs to the database, not to this game.
            file.header.clear();
            info.clear();
            continue;
        }

        if (!in_section)
            continue;

        if (is_comment(line)) {
            const std::string comment = comment_text(line);
            if (file.header.empty())
                file.header = comment;

            const auto entry = parse_key_value(comment);
            if (current && entry && (entry->first == "VALUE")) {
                pending_values.push_back({ entry->second, file.cheats[*current].lines.size(), line_number });
            } else if (current && file.cheats[*current].lines.empty()) {
                auto &description = file.cheats[*current].description;
                if (!description.empty())
                    description += '\n';
                description += (entry && ((entry->first == "DETAILS") || (entry->first == "DESCRIPTION"))) ? entry->second : comment;
            } else {
                info.read_comment(comment);
            }
            continue;
        }

        if (is_cheat_declaration(line)) {
            finish_cheat();
            info.mark_used();

            Cheat cheat;
            cheat.info = info.info();
            cheat.enabled_on_boot = line[2] == '1';
            cheat.name = string_utils::trim_copy(std::string_view(line).substr(3));
            cheat.line_number = line_number;
            cheat.last_line_number = line_number;
            if (cheat.name.empty())
                cheat.name = fmt::format("Cheat {}", file.cheats.size() + 1);

            file.cheats.push_back(std::move(cheat));
            current = file.cheats.size() - 1;
            continue;
        }

        if (line[0] != '$') {
            LOG_DEBUG("Ignoring unknown line {} of cheat file {}: {}", line_number, path, line);
            continue;
        }

        if (!current) {
            LOG_WARN("Ignoring code line {} of cheat file {}, it does not belong to any cheat", line_number, path);
            continue;
        }

        file.cheats[*current].last_line_number = line_number;

        CodeLine code;
        if (!parse_code_line(line, code)) {
            LOG_ERROR("Failed to parse code line {} of cheat file {}: {}", line_number, path, line);
            file.cheats[*current].broken = true;
            continue;
        }

        file.cheats[*current].lines.push_back(code);
        file.cheats[*current].code_line_numbers.push_back(line_number);
    }
    finish_cheat();

    // A declaration without any code line would silently do nothing, drop it.
    std::erase_if(file.cheats, [&](const Cheat &cheat) {
        if (!cheat.lines.empty())
            return false;
        LOG_WARN("Cheat '{}' of {} has no code line, ignoring it", cheat.name, path);
        return true;
    });

    return file;
}

CheatFile parse_cheat_file(const fs::path &path, const std::string &title_id) {
    std::ifstream stream(path.c_str());
    if (!stream.is_open()) {
        LOG_ERROR("Failed to open cheat file {}", path);
        return { .path = path, .title_id = title_id };
    }

    CheatFile file = parse_cheats(stream, path, title_id);

    size_t code_count = 0;
    for (const auto &cheat : file.cheats)
        code_count += cheat.lines.size();
    LOG_INFO("Loaded {} cheats ({} codes) for {} from {}", file.cheats.size(), code_count, title_id, path);

    return file;
}

// Whether `line` declares `cheat`, whatever its `_V0`/`_V1` marker is.
static bool is_declaration_of(const std::string &line, const Cheat &cheat) {
    const std::string declaration = clean_line(line);
    if (!is_cheat_declaration(declaration))
        return false;

    // A cheat without a name got one while it was parsed.
    const std::string name = string_utils::trim_copy(std::string_view(declaration).substr(3));
    return name.empty() || (name == cheat.name);
}

// Which of `lines` the cheats of `title_id` are read from, see `parse_cheats`.
static std::vector<bool> find_section_lines(const std::vector<std::string> &lines, const std::string &title_id) {
    const std::string wanted = string_utils::toupper(title_id);
    std::vector<bool> in_sections(lines.size());
    bool in_section = true;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (const std::string line = clean_line(lines[i]); is_section_declaration(line))
            in_section = section_title_id(line) == wanted;
        in_sections[i] = in_section;
    }
    return in_sections;
}

// Rewrite the digit of the `_V` markers and the changed values of `file` in its `lines`. False when those are others.
static bool update_lines(const CheatFile &file, std::vector<std::string> &lines) {
    // Another game of a database may have the same cheat where this one was.
    const auto in_section = find_section_lines(lines, file.title_id);
    // Declaration line numbers stay valid even though empty cheats were dropped while parsing.
    for (const auto &cheat : file.cheats) {
        if ((cheat.line_number == 0) || (cheat.line_number > lines.size()) || !in_section[cheat.line_number - 1])
            return false;

        std::string &line = lines[cheat.line_number - 1];
        // Only a BOM or blanks precede the marker, which may be spelled `_v` too.
        const auto marker = line.find('_');
        if ((marker == std::string::npos) || !is_declaration_of(line, cheat))
            return false;

        line[marker + 2] = cheat.enabled ? '1' : '0';

        for (const auto &value : cheat.values) {
            for (size_t i = 0; i < value.lines.size(); ++i) {
                const size_t index = value.lines[i];
                if (cheat.lines[index].second == value.saved_bits[i])
                    continue;

                const size_t number = cheat.code_line_numbers[index];
                if ((number > lines.size()) || !in_section[number - 1] || !replace_code_value(lines[number - 1], cheat.lines[index]))
                    return false;
            }
        }
    }
    return true;
}

bool save_cheat_file(const CheatFile &file) {
    if (file.path.empty())
        return false;

    std::error_code error;
    if (!fs::is_regular_file(file.path, error)) {
        LOG_ERROR("Failed to open cheat file {} for reading", file.path);
        return false;
    }

    std::vector<std::string> lines = read_lines(file.path);
    if (!update_lines(file, lines)) {
        LOG_WARN("Cheat file {} changed on disk since it was loaded, not saving", file.path);
        return false;
    }

    if (!write_lines(file.path, lines))
        return false;

    LOG_INFO("Saved the state of {} cheats to {}", file.cheats.size(), file.path);

    return true;
}

uint32_t encode_value(const CheatValue &value, double number) {
    number = std::clamp(number, value.minimum, value.maximum);
    if (value.type == ValueType::float32)
        return std::bit_cast<uint32_t>(static_cast<float>(number));

    const auto bits = static_cast<uint32_t>(static_cast<int64_t>(std::llround(number)));
    return bits & static_cast<uint32_t>(integer_limit(value.width) - 1);
}

double decode_value(const CheatValue &value, uint32_t bits) {
    if (value.type == ValueType::float32)
        return std::bit_cast<float>(bits);

    bits &= static_cast<uint32_t>(integer_limit(value.width) - 1);
    const double limit = integer_limit(value.width);
    return ((value.type == ValueType::signed_int) && (bits >= limit / 2)) ? (bits - limit) : bits;
}

void set_value_bits(Cheat &cheat, size_t value_index, uint32_t bits) {
    if (value_index >= cheat.values.size())
        return;

    auto &value = cheat.values[value_index];
    value.bits = bits;
    for (const size_t index : value.lines)
        cheat.lines[index].second = bits;
}

bool is_value_changed(const Cheat &cheat, const CheatValue &value) {
    for (size_t i = 0; i < value.lines.size(); ++i) {
        if (cheat.lines[value.lines[i]].second != value.saved_bits[i])
            return true;
    }
    return false;
}

bool is_value_default(const Cheat &cheat, const CheatValue &value) {
    return std::ranges::all_of(value.lines, [&](size_t index) { return cheat.lines[index].second == value.default_bits; });
}

void discard_value_changes(Cheat &cheat) {
    for (auto &value : cheat.values) {
        value.bits = value.saved_bits.front();
        for (size_t i = 0; i < value.lines.size(); ++i)
            cheat.lines[value.lines[i]].second = value.saved_bits[i];
    }
}

// Whether `index` is a code line whose last word the user can change.
static bool holds_value(const Cheat &cheat, size_t index) {
    return std::ranges::any_of(cheat.values, [index](const CheatValue &value) { return std::ranges::find(value.lines, index) != value.lines.end(); });
}

static bool has_same_codes(const Cheat &a, const Cheat &b) {
    if (a.lines.size() != b.lines.size())
        return false;
    for (size_t i = 0; i < a.lines.size(); ++i) {
        if ((a.lines[i].control != b.lines[i].control) || (a.lines[i].first != b.lines[i].first))
            return false;
        if ((a.lines[i].second != b.lines[i].second) && !(holds_value(a, i) && holds_value(b, i)))
            return false;
    }
    return true;
}

static void keep_unsaved_changes(const Cheat &before, Cheat &after) {
    // A toggle that was not touched follows the file, whose marker may have changed.
    if (before.enabled != before.enabled_on_boot)
        after.enabled = before.enabled;

    for (size_t i = 0; i < after.values.size(); ++i) {
        for (const auto &previous : before.values) {
            if ((previous.name == after.values[i].name) && (previous.type == after.values[i].type) && is_value_changed(before, previous))
                set_value_bits(after, i, encode_value(after.values[i], decode_value(previous, previous.bits)));
        }
    }
}

void keep_unsaved_changes(const std::vector<Cheat> &before, std::vector<Cheat> &after) {
    // A file may repeat a name, for each version of the game or even within one.
    const auto same_cheat = [](const Cheat &a, const Cheat &b) {
        return (a.name == b.name) && (a.info.version == b.info.version) && (a.info.nid == b.info.nid);
    };
    const auto may_be_same_cheat = [](const Cheat &a, const Cheat &b) {
        return (a.name == b.name) && (a.info.version.empty() || b.info.version.empty() || (a.info.version == b.info.version))
            && (!a.info.nid || !b.info.nid || (a.info.nid == b.info.nid));
    };

    std::vector<bool> used(before.size());
    std::vector<bool> matched(after.size());
    const auto match = [&](const auto &matches) {
        for (size_t i = 0; i < after.size(); ++i) {
            for (size_t j = 0; !matched[i] && (j < before.size()); ++j) {
                if (used[j] || !matches(before[j], after[i]))
                    continue;
                used[j] = true;
                matched[i] = true;
                keep_unsaved_changes(before[j], after[i]);
            }
        }
    };

    match([&](const Cheat &a, const Cheat &b) { return same_cheat(a, b) && has_same_codes(a, b); });
    match([&](const Cheat &a, const Cheat &b) { return may_be_same_cheat(a, b) && has_same_codes(a, b); });
    // The codes of the others changed. When one was added or removed too, nothing tells which is which.
    match([&](const Cheat &a, const Cheat &b) {
        const auto same = [&](const Cheat &other) { return same_cheat(a, other); };
        return same_cheat(a, b) && (std::ranges::count_if(before, same) == std::ranges::count_if(after, same));
    });
}

// Which of `lines` are in the sections of each game.
static std::map<std::string, std::vector<size_t>> split_sections(const std::vector<std::string> &lines) {
    std::map<std::string, std::vector<size_t>> sections;
    std::vector<size_t> *section = nullptr;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string line = clean_line(lines[i]);
        if (is_section_declaration(line)) {
            const auto title_id = section_title_id(line);
            section = title_id.empty() ? nullptr : &sections[title_id];
        }
        if (section)
            section->push_back(i);
    }
    return sections;
}

static std::vector<std::string> split_lines(const std::string &text) {
    std::vector<std::string> lines;
    std::istringstream stream(text);
    for (std::string line; std::getline(stream, line);)
        lines.push_back(std::move(line));
    return lines;
}

size_t count_database_games(const std::string &contents) {
    return split_sections(split_lines(contents)).size();
}

bool update_database(const fs::path &path, const std::string &contents) {
    std::vector<std::string> lines = split_lines(contents);
    const auto sections = split_sections(lines);
    if (sections.empty())
        return false;

    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    if (!fs::exists(path, error))
        return write_lines(path, lines);

    const std::vector<std::string> previous_lines = read_lines(path);
    const auto parse_section = [&path](const std::string &title_id, const std::vector<std::string> &section) {
        std::stringstream stream;
        for (const auto &line : section)
            stream << line << '\n';
        return parse_cheats(stream, path, title_id);
    };
    const auto pick_lines = [](const std::vector<std::string> &from, const std::vector<size_t> &indices) {
        std::vector<std::string> picked;
        picked.reserve(indices.size());
        for (const size_t index : indices)
            picked.push_back(from[index]);
        return picked;
    };

    for (const auto &[title_id, previous_indices] : split_sections(previous_lines)) {
        const auto section = sections.find(title_id);
        if (section == sections.end())
            continue;

        CheatFile previous = parse_section(title_id, pick_lines(previous_lines, previous_indices));
        std::vector<std::string> section_lines = pick_lines(lines, section->second);
        CheatFile current = parse_section(title_id, section_lines);

        // Here everything that is not what the author of the cheat picked counts as a change of the user.
        for (auto &cheat : previous.cheats) {
            cheat.enabled = cheat.enabled_on_boot;
            cheat.enabled_on_boot = !cheat.enabled;
            for (auto &value : cheat.values) {
                if (value.bits != value.default_bits)
                    value.saved_bits.assign(value.lines.size(), value.default_bits);
            }
        }
        for (auto &cheat : current.cheats)
            cheat.enabled = cheat.enabled_on_boot;
        keep_unsaved_changes(previous.cheats, current.cheats);

        if (!update_lines(current, section_lines))
            return false;
        for (size_t i = 0; i < section_lines.size(); ++i)
            lines[section->second[i]] = std::move(section_lines[i]);
    }

    fs::path backup = path;
    backup += ".bak";
    fs::copy_file(path, backup, fs::copy_options::overwrite_existing, error);
    if (error) {
        LOG_ERROR("Failed to back up cheat file {}: {}", path, error.message());
        return false;
    }

    return write_lines(path, lines);
}

Compatibility check_compatibility(const CheatInfo &info, const std::string &app_version, std::optional<uint32_t> nid) {
    if (info.nid && nid)
        return (*info.nid == *nid) ? Compatibility::match : Compatibility::nid_mismatch;

    const auto expected = parse_versions(info.version);
    const auto actual = parse_versions(app_version);
    // Databases also write `Unknown` or `latest`, or a range, none of which says anything for sure.
    if (expected.empty() || actual.empty() || (info.version.find_first_of("+-~") != std::string::npos))
        return Compatibility::unknown;

    return (std::ranges::find(expected, actual.front()) != expected.end()) ? Compatibility::match : Compatibility::version_mismatch;
}

// Lines `cheat` of `title_id` spans in `lines`, as a half-open range. Nothing when another cheat or other codes are there
// by now.
static std::optional<std::pair<size_t, size_t>> find_cheat_lines(const std::vector<std::string> &lines, const std::string &title_id, const Cheat &cheat) {
    const size_t end = cheat.last_line_number;
    if ((cheat.line_number == 0) || (end < cheat.line_number) || (end > lines.size()))
        return std::nullopt;

    if (!is_declaration_of(lines[cheat.line_number - 1], cheat) || !find_section_lines(lines, title_id)[cheat.line_number - 1])
        return std::nullopt;

    size_t index = 0;
    for (size_t i = cheat.line_number; i < end; ++i) {
        const std::string line = clean_line(lines[i]);
        if (is_cheat_declaration(line) || is_section_declaration(line))
            return std::nullopt;

        CodeLine code;
        if (!line.starts_with('$') || !parse_code_line(line, code))
            continue;
        // The user may have picked another value since.
        if ((index >= cheat.lines.size()) || (code.control != cheat.lines[index].control) || (code.first != cheat.lines[index].first)
            || ((code.second != cheat.lines[index].second) && !holds_value(cheat, index)))
            return std::nullopt;
        ++index;
    }
    if (index != cheat.lines.size())
        return std::nullopt;

    return std::pair{ cheat.line_number - 1, end };
}

static std::string join_lines(const std::vector<std::string> &lines, std::pair<size_t, size_t> range) {
    std::string text;
    for (size_t i = range.first; i < range.second; ++i) {
        std::string_view line = lines[i];
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        text.append(line);
        text += '\n';
    }
    return text;
}

std::optional<std::string> read_cheat_text(const CheatFile &file, const Cheat &cheat) {
    const auto lines = read_lines(file.path);
    const auto range = find_cheat_lines(lines, file.title_id, cheat);
    if (!range)
        return std::nullopt;
    return join_lines(lines, *range);
}

bool replace_cheat_text(const CheatFile &file, const Cheat &cheat, const std::string &previous, const std::string &text) {
    auto lines = read_lines(file.path);
    const auto range = find_cheat_lines(lines, file.title_id, cheat);
    if (!range || (join_lines(lines, *range) != previous)) {
        LOG_WARN("Cheat file {} changed on disk since it was loaded, not saving", file.path);
        return false;
    }

    const std::string eol = lines[range->first].ends_with('\r') ? "\r" : "";
    std::vector<std::string> replacement;
    std::istringstream stream(text);
    for (std::string line; std::getline(stream, line);)
        replacement.push_back(line + eol);

    lines.erase(lines.begin() + range->first, lines.begin() + range->second);
    lines.insert(lines.begin() + range->first, replacement.begin(), replacement.end());
    return write_lines(file.path, lines);
}

std::string format_code_line(const CodeLine &code) {
    return fmt::format("${:04X} {:08X} {:08X}", code.control, code.first, code.second);
}

// What the comments of `lines` say about a cheat that follows them.
static CheatInfo info_after(const std::vector<std::string> &lines) {
    InfoReader info;
    bool in_description = false;
    for (const auto &raw : lines) {
        const std::string line = clean_line(raw);
        if (line.empty())
            continue;

        if (is_section_declaration(line)) {
            info.clear();
            in_description = false;
        } else if (is_cheat_declaration(line)) {
            info.mark_used();
            in_description = true;
        } else if (CodeLine code; (line[0] == '$') && parse_code_line(line, code)) {
            in_description = false;
        } else if (is_comment(line) && !in_description) {
            info.read_comment(comment_text(line));
        }
    }
    return info.info();
}

// `1.00` for the `01.00` of an app, the way cheat files spell it.
static std::string short_version(const std::string &version) {
    const auto versions = parse_versions(version);
    return (versions.size() == 1) ? fmt::format("{}.{:02}", versions[0] / 100, versions[0] % 100) : version;
}

bool append_cheat(const fs::path &path, const std::string &title_id, const Cheat &cheat) {
    std::error_code error;
    const bool exists = fs::exists(path, error);
    std::vector<std::string> lines = exists ? read_lines(path) : std::vector<std::string>{};

    // Keep the line endings the file already uses.
    const std::string eol = (!lines.empty() && lines.front().ends_with('\r')) ? "\r" : "";

    std::vector<std::string> added;
    added.push_back(fmt::format("_V{} {}", cheat.enabled_on_boot ? 1 : 0, cheat.name) + eol);
    for (const auto &code : cheat.lines)
        added.push_back(format_code_line(code) + eol);

    const std::string wanted = string_utils::toupper(title_id);
    bool has_sections = false;
    std::optional<size_t> section_end;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string line = clean_line(lines[i]);
        if (!is_section_declaration(line))
            continue;

        has_sections = true;
        if (section_title_id(line) == wanted) {
            section_end = i + 1;
            while ((*section_end < lines.size()) && !is_section_declaration(clean_line(lines[*section_end])))
                ++*section_end;
        }
    }

    if (!exists)
        lines.push_back(fmt::format("# {}", wanted));
    else if (has_sections && !section_end)
        lines.push_back(fmt::format("_S {}", wanted) + eol);

    size_t position = section_end.value_or(lines.size());
    // Right after the last code of the game, not after the blank lines that part it from the next one. Nor after a cheat
    // without any code, which would take the comments written below for its own.
    for (size_t i = position; i > 0; --i) {
        const std::string line = clean_line(lines[i - 1]);
        CodeLine code;
        if (is_section_declaration(line) || (line.starts_with('$') && parse_code_line(line, code)))
            break;
        if (is_cheat_declaration(line))
            position = i - 1;
    }
    while ((position > 0) && clean_line(lines[position - 1]).empty())
        --position;

    // Otherwise it would pass for a cheat of the version the last ones were written for.
    const CheatInfo inherited = info_after({ lines.begin(), lines.begin() + position });
    const auto compatibility = check_compatibility(inherited, cheat.info.version, cheat.info.nid);
    if ((compatibility == Compatibility::version_mismatch) || (compatibility == Compatibility::nid_mismatch)) {
        std::vector<std::string> comments{ eol };
        if (!cheat.info.version.empty())
            comments.push_back(fmt::format("# Version: {}", short_version(cheat.info.version)) + eol);
        if (cheat.info.nid)
            comments.push_back(fmt::format("# NID: 0x{:08X}", *cheat.info.nid) + eol);
        added.insert(added.begin(), comments.begin(), comments.end());
    }
    lines.insert(lines.begin() + position, added.begin(), added.end());

    if (!exists)
        fs::create_directories(path.parent_path(), error);
    if (!write_lines(path, lines))
        return false;

    LOG_INFO("Added cheat '{}' for {} to {}", cheat.name, wanted, path);
    return true;
}

} // namespace cheat

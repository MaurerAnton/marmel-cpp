// SPDX-License-Identifier: AGPL-3.0-only
// TUI text formatting: think-tag segment parser, terminal math Unicode formatter,
// markdown & ANSI line renderers, word-wrap line counting, and plan task line lookup.
// Rust origin: src/ui/tui/formatting.rs.

#include "marmel/ui/tui/formatting.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/plan_parse.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/ui/tui/theme.hpp"

namespace marmel::ui::tui {

namespace {

std::vector<std::string_view> split_lines_view(std::string_view s) {
    std::vector<std::string_view> out;
    if (s.empty()) {
        return out;
    }
    std::size_t start = 0;
    while (start <= s.size()) {
        const std::size_t nl = s.find('\n', start);
        if (nl == std::string_view::npos) {
            std::string_view line = s.substr(start);
            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1);
            }
            out.push_back(line);
            break;
        }
        std::string_view line = s.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        out.push_back(line);
        start = nl + 1;
        if (start == s.size()) {
            break;
        }
    }
    return out;
}

std::string replace_all(std::string_view s, std::string_view from, std::string_view to) {
    if (from.empty()) {
        return std::string(s);
    }
    std::string out;
    out.reserve(s.size());
    std::size_t pos = 0;
    while (pos < s.size()) {
        const std::size_t hit = s.find(from, pos);
        if (hit == std::string_view::npos) {
            out.append(s.substr(pos));
            break;
        }
        out.append(s.substr(pos, hit - pos));
        out.append(to);
        pos = hit + from.size();
    }
    return out;
}

std::string trim_copy(std::string_view s) {
    std::string_view t = text_util::trim(s);
    return std::string(t);
}

std::string replace_tabs(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\t') {
            out.append("    ");
        } else {
            out.push_back(c);
        }
    }
    return out;
}

bool is_math_operand_byte(unsigned char b) {
    return std::isalnum(b) != 0 || b == ')' || b == '}' || b == ']';
}

bool has_complete_latex_command(std::string_view s) {
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] != '\\') {
            ++i;
            continue;
        }
        std::size_t end = i + 1;
        while (end < s.size() && std::isalpha(static_cast<unsigned char>(s[end]))) {
            ++end;
        }
        if (end - (i + 1) >= 2) {
            return true;
        }
        i = std::max(end, i + 1);
    }
    return false;
}

bool has_delimited_script(std::string_view s) {
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char b = static_cast<unsigned char>(s[i]);
        if (b != '^' && b != '_') {
            continue;
        }
        if (i == 0 || !is_math_operand_byte(static_cast<unsigned char>(s[i - 1]))) {
            continue;
        }
        const std::string_view body = s.substr(i + 1);
        if (body.empty()) {
            continue;
        }
        const char32_t first = static_cast<unsigned char>(body[0]) < 0x80
            ? static_cast<char32_t>(body[0])
            : [&]() {
                  std::size_t p = 0;
                  return text_util::next_utf8_codepoint(body, p);
              }();
        if (first == '{') {
            if (body.size() > 1 && body.find('}', 1) != std::string_view::npos) {
                return true;
            }
            continue;
        }
        if (first < 0x80 && std::isalnum(static_cast<unsigned char>(first)) != 0) {
            const std::string_view rest = body.substr(1);
            if (rest.empty()) {
                return true;
            }
            std::size_t p = 0;
            const char32_t next = text_util::next_utf8_codepoint(rest, p);
            const bool next_alnum = next < 0x80 && std::isalnum(static_cast<unsigned char>(next)) != 0;
            if (!next_alnum && next != '_' && next != '{') {
                return true;
            }
        }
    }
    return false;
}

bool has_math_operator(std::string_view s) {
    std::size_t p = 0;
    while (p < s.size()) {
        const char32_t cp = text_util::next_utf8_codepoint(s, p);
        switch (cp) {
            case '=': case 0x2264: case 0x2265: case 0x2248: case 0x2260:
            case 0x2192: case 0x2190: case 0x00D7: case 0x00F7: case 0x00B7:
            case 0x00B1: case 0x2213: case 0x2211: case 0x220F: case 0x222B:
            case 0x221A: case 0x221E:
                return true;
            default:
                break;
        }
    }
    for (std::size_t i = 1; i + 1 < s.size(); ++i) {
        const unsigned char b = static_cast<unsigned char>(s[i]);
        if ((b == '+' || b == '-' || b == '*' || b == '/') &&
            is_math_operand_byte(static_cast<unsigned char>(s[i - 1])) &&
            is_math_operand_byte(static_cast<unsigned char>(s[i + 1]))) {
            return true;
        }
    }
    return false;
}

bool looks_like_math_span(std::string_view inner) {
    return has_complete_latex_command(inner) || has_delimited_script(inner) || has_math_operator(inner);
}

bool is_command_end(std::string_view s, std::size_t at) {
    if (at >= s.size()) {
        return true;
    }
    return std::isalnum(static_cast<unsigned char>(s[at])) == 0;
}

bool is_script_body_end(std::string_view s, std::size_t at) {
    if (at >= s.size()) {
        return true;
    }
    const unsigned char b = static_cast<unsigned char>(s[at]);
    return std::isalnum(b) == 0 && b != '_' && b != '{';
}

bool is_unicode_alnum(char32_t cp) noexcept {
    if (cp < 0x80) {
        return std::isalnum(static_cast<unsigned char>(cp)) != 0;
    }
    return (cp >= 0x00C0 && cp <= 0x024F) ||
           (cp >= 0x0370 && cp <= 0x052F) ||
           (cp >= 0x1E00 && cp <= 0x1EFF);
}

bool ends_with_math_operand(std::string_view out) {
    if (out.empty()) {
        return false;
    }
    std::size_t start = out.size();
    while (start > 0 && (static_cast<unsigned char>(out[start - 1]) & 0xC0u) == 0x80u) {
        --start;
    }
    std::size_t p = start;
    const char32_t cp = text_util::next_utf8_codepoint(out, p);
    if (cp == ')' || cp == '}' || cp == ']' || cp == '|') {
        return true;
    }
    return is_unicode_alnum(cp);
}

bool ends_with_lone_math_operand(std::string_view out) {
    if (out.empty()) {
        return false;
    }
    std::size_t start = out.size();
    while (start > 0 && (static_cast<unsigned char>(out[start - 1]) & 0xC0u) == 0x80u) {
        --start;
    }
    std::size_t p = start;
    const char32_t last = text_util::next_utf8_codepoint(out, p);
    if (last == ')' || last == '}' || last == ']' || last == '|') {
        return true;
    }
    const bool is_alnum = last < 0x80 ? (std::isalnum(static_cast<unsigned char>(last)) != 0) : false;
    if (!is_alnum) {
        return false;
    }
    if (start == 0) {
        return true;
    }
    std::size_t prev_start = start - 1;
    while (prev_start > 0 && (static_cast<unsigned char>(out[prev_start - 1]) & 0xC0u) == 0x80u) {
        --prev_start;
    }
    std::size_t pp = prev_start;
    const char32_t prev = text_util::next_utf8_codepoint(out, pp);
    return !(prev < 0x80 && std::isalnum(static_cast<unsigned char>(prev)) != 0);
}

std::size_t backtick_run_at(std::string_view text, std::size_t at) {
    if (at >= text.size() || text[at] != '`') {
        return 0;
    }
    std::size_t end = at;
    while (end < text.size() && text[end] == '`') {
        ++end;
    }
    return end - at;
}

std::vector<std::pair<bool, std::string_view>> split_on_inline_code_spans(std::string_view text) {
    std::vector<std::pair<bool, std::string_view>> parts;
    std::size_t plain_start = 0;
    std::size_t i = 0;
    while (i < text.size()) {
        const std::size_t open_len = backtick_run_at(text, i);
        if (open_len == 0) {
            ++i;
            continue;
        }
        const std::size_t nl = text.find('\n', i);
        const std::size_t line_end = (nl == std::string_view::npos) ? text.size() : nl;
        const std::string_view marker = text.substr(i, open_len);
        std::size_t search = i + open_len;
        std::size_t span_end = line_end;
        while (search < line_end) {
            const std::size_t rel = text.substr(search, line_end - search).find(marker);
            if (rel == std::string_view::npos) {
                break;
            }
            const std::size_t close = search + rel;
            const std::size_t run = backtick_run_at(text, close);
            if (run == open_len) {
                span_end = close + run;
                break;
            }
            search = close + run;
        }
        if (i > plain_start) {
            parts.emplace_back(false, text.substr(plain_start, i - plain_start));
        }
        parts.emplace_back(true, text.substr(i, span_end - i));
        i = span_end;
        plain_start = i;
    }
    if (plain_start < text.size()) {
        parts.emplace_back(false, text.substr(plain_start));
    }
    return parts;
}

std::optional<std::size_t> fence_marker_len(std::string_view line) {
    std::size_t i = 0;
    while (i < line.size() && line[i] == ' ') {
        ++i;
    }
    const std::string_view trimmed = line.substr(i);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    const char fence = trimmed[0];
    if (fence != '`' && fence != '~') {
        return std::nullopt;
    }
    std::size_t run = 0;
    while (run < trimmed.size() && trimmed[run] == fence) {
        ++run;
    }
    if (run < 3) {
        return std::nullopt;
    }
    const std::string_view rest = text_util::trim(trimmed.substr(run));
    bool ok = true;
    for (char c : rest) {
        const unsigned char b = static_cast<unsigned char>(c);
        if (!std::isalnum(b) && c != '-' && c != '_' && c != '.') {
            ok = false;
            break;
        }
    }
    if (rest.empty() || ok) {
        return run;
    }
    return std::nullopt;
}

bool is_single_line_fenced_code(std::string_view line) {
    if (line.empty() || (line[0] != '`' && line[0] != '~')) {
        return false;
    }
    const char fence = line[0];
    std::size_t open = 0;
    while (open < line.size() && line[open] == fence) {
        ++open;
    }
    if (open < 3) {
        return false;
    }
    const std::string_view body = text_util::trim_end(line.substr(open));
    std::size_t close = 0;
    while (close < body.size() && body[body.size() - 1 - close] == fence) {
        ++close;
    }
    return close >= open && close < body.size();
}

bool looks_like_fenced_code(std::string_view text) {
    const auto lines = split_lines_view(text);
    if (lines.empty()) {
        return false;
    }
    return fence_marker_len(lines[0]).has_value() || is_single_line_fenced_code(lines[0]);
}

std::string format_math_outside_code(std::string_view text);
std::string format_math_chunk(std::string_view text) {
    if (has_complete_latex_command(text) || has_delimited_script(text)) {
        return format_math_expr(text);
    }
    return std::string(text);
}

std::string format_math_outside_code(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    std::size_t i = 0;

    while (i < text.size()) {
        if (text[i] == '$') {
            if (i + 1 < text.size() && text[i + 1] == '$') {
                const std::size_t start = i + 2;
                const std::size_t end_rel = text.substr(start).find("$$");
                if (end_rel != std::string_view::npos) {
                    const std::size_t end = start + end_rel;
                    const std::string_view inner = text.substr(start, end - start);
                    result.append("  ");
                    result.append(format_math_expr(text_util::trim(inner)));
                    i = end + 2;
                } else {
                    const std::string_view inner = text.substr(start);
                    result.append("  ");
                    result.append(format_math_expr(text_util::trim(inner)));
                    break;
                }
            } else {
                const std::size_t start = i + 1;
                const std::size_t end_rel = text.substr(start).find('$');
                if (end_rel != std::string_view::npos) {
                    const std::size_t end = start + end_rel;
                    const std::string_view inner = text.substr(start, end - start);
                    const std::string_view trimmed_inner = text_util::trim(inner);
                    bool is_plain_number = !trimmed_inner.empty();
                    if (is_plain_number) {
                        for (char c : trimmed_inner) {
                            if (!(std::isdigit(static_cast<unsigned char>(c)) || c == '.' || c == ',')) {
                                is_plain_number = false;
                                break;
                            }
                        }
                    }
                    if (!is_plain_number && looks_like_math_span(inner)) {
                        result.append(format_math_expr(inner));
                        i = end + 1;
                        continue;
                    }
                    result.push_back('$');
                    result.append(inner);
                    result.push_back('$');
                    i = end + 1;
                } else {
                    result.push_back('$');
                    ++i;
                }
            }
        } else {
            const std::size_t next_dollar_rel = text.substr(i).find('$');
            const std::size_t next_dollar = (next_dollar_rel == std::string_view::npos)
                ? text.size()
                : (i + next_dollar_rel);
            const std::string_view chunk = text.substr(i, next_dollar - i);
            result.append(format_math_chunk(chunk));
            i = next_dollar;
        }
    }
    return result;
}

struct MathSymbol {
    std::string_view cmd;
    std::string_view repl;
};

// ANSI SGR state application shared by parse_ansi_lines.
void apply_sgr_code(Style& style, int code) {
    switch (code) {
        case 0: style = Style{}; break;
        case 1: style.mods |= modifier::BOLD; break;
        case 2: style.mods |= modifier::DIM; break;
        case 3: style.mods |= modifier::ITALIC; break;
        case 4: style.mods |= modifier::UNDERLINED; break;
        case 7: style.mods |= modifier::REVERSED; break;
        case 9: style.mods |= modifier::CROSSED_OUT; break;
        case 22: style.mods &= static_cast<std::uint16_t>(~(modifier::BOLD | modifier::DIM)); break;
        case 23: style.mods &= static_cast<std::uint16_t>(~modifier::ITALIC); break;
        case 24: style.mods &= static_cast<std::uint16_t>(~modifier::UNDERLINED); break;
        case 27: style.mods &= static_cast<std::uint16_t>(~modifier::REVERSED); break;
        case 29: style.mods &= static_cast<std::uint16_t>(~modifier::CROSSED_OUT); break;
        case 30: style.fg = Color::black(); break;
        case 31: style.fg = Color::red(); break;
        case 32: style.fg = Color::green(); break;
        case 33: style.fg = Color::yellow(); break;
        case 34: style.fg = Color::blue(); break;
        case 35: style.fg = Color::magenta(); break;
        case 36: style.fg = Color::cyan(); break;
        case 37: style.fg = Color::white(); break;
        case 39: style.fg = Color::reset(); break;
        case 40: style.bg = Color::black(); break;
        case 41: style.bg = Color::red(); break;
        case 42: style.bg = Color::green(); break;
        case 43: style.bg = Color::yellow(); break;
        case 44: style.bg = Color::blue(); break;
        case 45: style.bg = Color::magenta(); break;
        case 46: style.bg = Color::cyan(); break;
        case 47: style.bg = Color::white(); break;
        case 49: style.bg = Color::reset(); break;
        case 90: style.fg = Color::dark_gray(); break;
        case 91: style.fg = Color::light_red(); break;
        case 92: style.fg = Color::light_green(); break;
        case 93: style.fg = Color::light_yellow(); break;
        case 94: style.fg = Color::light_blue(); break;
        case 95: style.fg = Color::light_magenta(); break;
        case 96: style.fg = Color::light_cyan(); break;
        case 97: style.fg = Color::white(); break;
        case 100: style.bg = Color::black(); break;
        case 101: style.bg = Color::red(); break;
        case 102: style.bg = Color::green(); break;
        case 103: style.bg = Color::yellow(); break;
        case 104: style.bg = Color::blue(); break;
        case 105: style.bg = Color::magenta(); break;
        case 106: style.bg = Color::cyan(); break;
        case 107: style.bg = Color::white(); break;
        default: break;
    }
}

void apply_sgr_params(Style& style, std::string_view seq) {
    if (seq.empty()) {
        style = Style{};
        return;
    }
    std::vector<int> nums;
    std::size_t start = 0;
    while (start <= seq.size()) {
        const std::size_t semi = seq.find(';', start);
        const std::string_view tok = (semi == std::string_view::npos)
            ? seq.substr(start)
            : seq.substr(start, semi - start);
        if (tok.empty()) {
            nums.push_back(0);
        } else {
            try {
                nums.push_back(std::stoi(std::string(tok)));
            } catch (...) {
                nums.push_back(0);
            }
        }
        if (semi == std::string_view::npos) {
            break;
        }
        start = semi + 1;
    }
    for (std::size_t i = 0; i < nums.size(); ++i) {
        const int code = nums[i];
        if (code == 38 || code == 48) {
            const bool is_fg = (code == 38);
            if (i + 1 < nums.size()) {
                if (nums[i + 1] == 5 && i + 2 < nums.size()) {
                    const auto idx = static_cast<std::uint8_t>(std::clamp(nums[i + 2], 0, 255));
                    if (is_fg) style.fg = Color::indexed(idx);
                    else style.bg = Color::indexed(idx);
                    i += 2;
                    continue;
                }
                if (nums[i + 1] == 2 && i + 4 < nums.size()) {
                    const auto r = static_cast<std::uint8_t>(std::clamp(nums[i + 2], 0, 255));
                    const auto g = static_cast<std::uint8_t>(std::clamp(nums[i + 3], 0, 255));
                    const auto b = static_cast<std::uint8_t>(std::clamp(nums[i + 4], 0, 255));
                    if (is_fg) style.fg = Color::rgb(r, g, b);
                    else style.bg = Color::rgb(r, g, b);
                    i += 4;
                    continue;
                }
            }
            continue;
        }
        apply_sgr_code(style, code);
    }
}

std::vector<Span> parse_inline_markdown(std::string_view text, Style base_style) {
    std::vector<Span> spans;
    std::string buf;
    auto flush = [&]() {
        if (!buf.empty()) {
            spans.push_back(Span::styled(std::move(buf), base_style));
            buf.clear();
        }
    };

    std::size_t i = 0;
    while (i < text.size()) {
        if (text[i] == '`') {
            std::size_t run = 0;
            while (i + run < text.size() && text[i + run] == '`') {
                ++run;
            }
            const std::string_view marker = text.substr(i, run);
            const std::size_t close = text.find(marker, i + run);
            if (close != std::string_view::npos) {
                flush();
                Style code_style = base_style.with_fg(Color::light_cyan()).with_bg(Color::dark_gray());
                spans.push_back(Span::styled(std::string(text.substr(i + run, close - (i + run))), code_style));
                i = close + run;
                continue;
            }
        }
        if (i + 1 < text.size() && text[i] == '*' && text[i + 1] == '*') {
            const std::size_t close = text.find("**", i + 2);
            if (close != std::string_view::npos && close > i + 2) {
                flush();
                Style bold_style = base_style.bold();
                spans.push_back(Span::styled(std::string(text.substr(i + 2, close - (i + 2))), bold_style));
                i = close + 2;
                continue;
            }
        }
        if (text[i] == '*') {
            const std::size_t close = text.find('*', i + 1);
            if (close != std::string_view::npos && close > i + 1 && (close + 1 >= text.size() || text[close + 1] != '*')) {
                flush();
                Style italic_style = base_style.italic();
                spans.push_back(Span::styled(std::string(text.substr(i + 1, close - (i + 1))), italic_style));
                i = close + 1;
                continue;
            }
        }
        buf.push_back(text[i]);
        ++i;
    }
    flush();
    if (spans.empty()) {
        spans.push_back(Span::styled(std::string(text), base_style));
    }
    return spans;
}

} // namespace

std::pair<Style, bool> message_style(std::string_view msg) {
    const auto lines = split_lines_view(msg);
    const std::string_view first = lines.empty() ? std::string_view{} : lines.front();
    auto starts = [&](std::string_view p) { return first.starts_with(p); };
    if (starts("--- Turn") || starts("=== Turn")) {
        return {Style{}.with_fg(Color::dark_gray()).bold(), true};
    }
    if (starts("[Status] ") || starts("[CLI] ")) {
        return {Style{}.with_fg(Color::yellow()), true};
    }
    if (starts("System Error: ")) {
        return {Style{}.with_fg(Color::red()).bold(), true};
    }
    if (starts("User: ") || starts("User (Steer): ")) {
        return {Style{}.with_fg(Color::light_cyan()).bold(), true};
    }
    if (starts("Marmennill: ") || starts("[Steer Arbitrator]")) {
        return {Style{}.with_fg(Color::light_yellow()).bold(), true};
    }
    if (first.starts_with('[') && first.ends_with("completed.")) {
        return {Style{}.with_fg(Color::green()), true};
    }
    if (first.starts_with('[') &&
        (first.ends_with("failed.") || first.ends_with("failed]") ||
         first.find(" failed:") != std::string_view::npos ||
         first.find(" failed]") != std::string_view::npos)) {
        return {Style{}.with_fg(Color::red()).bold(), true};
    }
    return {Style{}, false};
}

Style thought_style() {
    return theme::thought();
}

std::vector<LineSegment> parse_line_segments(std::string_view line, bool& in_think) {
    std::vector<LineSegment> segments;
    if (line.empty()) {
        segments.push_back({in_think ? LineSegmentKind::Think : LineSegmentKind::Normal, {}});
        return segments;
    }
    std::size_t cursor = 0;
    while (cursor < line.size()) {
        if (in_think) {
            std::size_t best_idx = std::string_view::npos;
            std::size_t best_len = 0;
            for (const auto& [tag, len] : std::array<std::pair<std::string_view, std::size_t>, 2>{{
                     {"</think>", 8}, {"</thought>", 10}}}) {
                const std::size_t idx = line.substr(cursor).find(tag);
                if (idx != std::string_view::npos) {
                    const std::size_t abs = cursor + idx;
                    if (best_idx == std::string_view::npos || abs < best_idx) {
                        best_idx = abs;
                        best_len = len;
                    }
                }
            }
            if (best_idx != std::string_view::npos) {
                const std::string_view part = line.substr(cursor, best_idx - cursor);
                if (!part.empty()) {
                    segments.push_back({LineSegmentKind::Think, std::string(part)});
                }
                in_think = false;
                cursor = best_idx + best_len;
            } else {
                const std::string_view part = line.substr(cursor);
                if (!part.empty()) {
                    segments.push_back({LineSegmentKind::Think, std::string(part)});
                }
                break;
            }
        } else {
            std::size_t best_idx = std::string_view::npos;
            std::size_t best_len = 0;
            for (const auto& [tag, len] : std::array<std::pair<std::string_view, std::size_t>, 2>{{
                     {"<think>", 7}, {"<thought>", 9}}}) {
                const std::size_t idx = line.substr(cursor).find(tag);
                if (idx != std::string_view::npos) {
                    const std::size_t abs = cursor + idx;
                    if (best_idx == std::string_view::npos || abs < best_idx) {
                        best_idx = abs;
                        best_len = len;
                    }
                }
            }
            if (best_idx != std::string_view::npos) {
                const std::string_view part = line.substr(cursor, best_idx - cursor);
                if (!part.empty()) {
                    segments.push_back({LineSegmentKind::Normal, std::string(part)});
                }
                in_think = true;
                cursor = best_idx + best_len;
            } else {
                const std::string_view part = line.substr(cursor);
                if (!part.empty()) {
                    segments.push_back({LineSegmentKind::Normal, std::string(part)});
                }
                break;
            }
        }
    }
    return segments;
}

std::string strip_think_tags(std::string_view line) {
    std::string out = replace_all(line, "<think>", "");
    out = replace_all(out, "</think>", "");
    out = replace_all(out, "<thought>", "");
    out = replace_all(out, "</thought>", "");
    return out;
}

std::string format_terminal_math(std::string_view text) {
    if (text.find('$') == std::string_view::npos &&
        text.find('\\') == std::string_view::npos &&
        text.find('^') == std::string_view::npos &&
        text.find('_') == std::string_view::npos) {
        return std::string(text);
    }
    if (looks_like_fenced_code(text)) {
        return std::string(text);
    }
    std::string out;
    out.reserve(text.size());
    for (const auto& [is_code, chunk] : split_on_inline_code_spans(text)) {
        if (is_code) {
            out.append(chunk);
        } else {
            out.append(format_math_outside_code(chunk));
        }
    }
    return out;
}

std::string format_math_expr(std::string_view expr) {
    if (expr.find('\\') == std::string_view::npos &&
        expr.find('^') == std::string_view::npos &&
        expr.find('_') == std::string_view::npos &&
        expr.find('|') == std::string_view::npos) {
        return std::string(expr);
    }

    static constexpr MathSymbol SYMBOLS[] = {
        {"\\rightarrow", "→"}, {"\\leftarrow", "←"}, {"\\approx", "≈"},
        {"\\cdots", "…"},      {"\\qquad", "    "},   {"\\lambda", "λ"},
        {"\\Delta", "Δ"},      {"\\infty", "∞"},      {"\\alpha", "α"},
        {"\\gamma", "γ"},      {"\\theta", "θ"},      {"\\sigma", "σ"},
        {"\\omega", "ω"},      {"\\times", "×"},      {"\\cdot", "·"},
        {"\\dots", "…"},       {"\\quad", "  "},      {"\\beta", "β"},
        {"\\prod", "∏"},       {"\\leq", "≤"},        {"\\geq", "≥"},
        {"\\neq", "≠"},        {"\\sum", "∑"},        {"\\int", "∫"},
        {"\\pm", "±"},         {"\\mp", "∓"},         {"\\le", "≤"},
        {"\\ge", "≥"},         {"\\ne", "≠"},         {"\\to", "→"},
        {"\\mu", "μ"},         {"\\pi", "π"},
    };

    static constexpr MathSymbol SUPERSCRIPTS[] = {
        {"^{+}", "⁺"}, {"^{-}", "⁻"}, {"^{0}", "⁰"}, {"^{1}", "¹"},
        {"^{2}", "²"}, {"^{3}", "³"}, {"^{4}", "⁴"}, {"^{5}", "⁵"},
        {"^{6}", "⁶"}, {"^{7}", "⁷"}, {"^{8}", "⁸"}, {"^{9}", "⁹"},
        {"^{n}", "ⁿ"}, {"^{t}", "ᵗ"}, {"^{T}", "ᵀ"},
        {"^0", "⁰"},   {"^1", "¹"},   {"^2", "²"},   {"^3", "³"},
        {"^4", "⁴"},   {"^5", "⁵"},   {"^6", "⁶"},   {"^7", "⁷"},
        {"^8", "⁸"},   {"^9", "⁹"},   {"^n", "ⁿ"},   {"^t", "ᵗ"},
        {"^T", "ᵀ"},
    };

    static constexpr MathSymbol SUBSCRIPTS[] = {
        {"_{0}", "₀"}, {"_{1}", "₁"}, {"_{2}", "₂"}, {"_{3}", "₃"},
        {"_{4}", "₄"}, {"_{5}", "₅"}, {"_{6}", "₆"}, {"_{7}", "₇"},
        {"_{8}", "₈"}, {"_{9}", "₉"}, {"_{i}", "ᵢ"}, {"_{n}", "ₙ"},
        {"_{x}", "ₓ"}, {"_{y}", "ᵧ"}, {"_{z}", "₂"},
        {"_0", "₀"},   {"_1", "₁"},   {"_2", "₂"},   {"_3", "₃"},
        {"_4", "₄"},   {"_5", "₅"},   {"_6", "₆"},   {"_7", "₇"},
        {"_8", "₈"},   {"_9", "₉"},   {"_i", "ᵢ"},   {"_n", "ₙ"},
        {"_x", "ₓ"},   {"_y", "ᵧ"},
    };

    std::string out;
    out.reserve(expr.size());
    std::size_t cursor = 0;

    while (cursor < expr.size()) {
        const std::string_view rest = expr.substr(cursor);
        const char first_byte = rest[0];

        if (first_byte == '\\') {
            if (rest.starts_with("\\|")) {
                out.push_back('|');
                cursor += 2;
                continue;
            }
            if (rest.starts_with("\\text{")) {
                const std::string_view stripped = rest.substr(6);
                const std::size_t end_rel = stripped.find('}');
                if (end_rel != std::string_view::npos) {
                    out.append(stripped.substr(0, end_rel));
                    cursor += 6 + end_rel + 1;
                    continue;
                }
            }
            if (rest.starts_with("\\sqrt{")) {
                const std::string_view stripped = rest.substr(6);
                const std::size_t end_rel = stripped.find('}');
                if (end_rel != std::string_view::npos) {
                    const std::string_view inner = stripped.substr(0, end_rel);
                    out.append("√(");
                    out.append(format_math_expr(inner));
                    out.push_back(')');
                    cursor += 6 + end_rel + 1;
                    continue;
                }
            }
            if (rest.starts_with("\\frac{")) {
                const std::string_view stripped = rest.substr(6);
                const std::size_t mid_rel = stripped.find("}{");
                if (mid_rel != std::string_view::npos) {
                    const std::size_t end_rel = stripped.substr(mid_rel + 2).find('}');
                    if (end_rel != std::string_view::npos) {
                        const std::string_view num = stripped.substr(0, mid_rel);
                        const std::string_view den = stripped.substr(mid_rel + 2, end_rel);
                        out.push_back('(');
                        out.append(format_math_expr(num));
                        out.append(")/(");
                        out.append(format_math_expr(den));
                        out.push_back(')');
                        cursor += 6 + mid_rel + 2 + end_rel + 1;
                        continue;
                    }
                }
            }
            bool matched = false;
            for (const auto& sym : SYMBOLS) {
                if (rest.starts_with(sym.cmd) && is_command_end(rest, sym.cmd.size())) {
                    out.append(sym.repl);
                    cursor += sym.cmd.size();
                    matched = true;
                    break;
                }
            }
            if (matched) {
                continue;
            }
        } else if (first_byte == '^') {
            bool matched = false;
            if (ends_with_math_operand(out)) {
                for (const auto& sym : SUPERSCRIPTS) {
                    if (rest.starts_with(sym.cmd) &&
                        (sym.cmd.ends_with('}') || is_script_body_end(rest, sym.cmd.size()))) {
                        out.append(sym.repl);
                        cursor += sym.cmd.size();
                        matched = true;
                        break;
                    }
                }
            }
            if (matched) {
                continue;
            }
        } else if (first_byte == '_') {
            bool matched = false;
            if (ends_with_lone_math_operand(out)) {
                for (const auto& sym : SUBSCRIPTS) {
                    if (rest.starts_with(sym.cmd) &&
                        (sym.cmd.ends_with('}') || is_script_body_end(rest, sym.cmd.size()))) {
                        out.append(sym.repl);
                        cursor += sym.cmd.size();
                        matched = true;
                        break;
                    }
                }
            }
            if (matched) {
                continue;
            }
        }

        std::size_t p = 0;
        const char32_t ch = text_util::next_utf8_codepoint(rest, p);
        const std::size_t consumed = std::max<std::size_t>(p, 1);
        out.append(rest.substr(0, consumed));
        cursor += consumed;
        (void)ch;
    }
    return out;
}

std::vector<Line> parse_ansi_lines(std::string_view input) {
    std::vector<Line> out;
    if (input.find('\x1b') == std::string_view::npos) {
        for (std::string_view l : split_lines_view(input)) {
            out.push_back(Line::raw(std::string(l)));
        }
        return out;
    }

    Style current;
    Line cur_line;
    std::string span_buf;
    auto flush_span = [&]() {
        if (!span_buf.empty()) {
            cur_line.spans.push_back(Span::styled(std::move(span_buf), current));
            span_buf.clear();
        }
    };

    std::size_t i = 0;
    while (i < input.size()) {
        if (input[i] == '\x1b' && i + 1 < input.size() && input[i + 1] == '[') {
            const std::size_t end = input.find_first_of("@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~", i + 2);
            if (end != std::string_view::npos) {
                const char final_ch = input[end];
                if (final_ch == 'm') {
                    flush_span();
                    apply_sgr_params(current, input.substr(i + 2, end - (i + 2)));
                    i = end + 1;
                    continue;
                }
                i = end + 1;
                continue;
            }
        }
        if (input[i] == '\n') {
            flush_span();
            out.push_back(std::move(cur_line));
            cur_line = Line{};
            current = Style{};
            ++i;
            continue;
        }
        if (input[i] == '\r') {
            ++i;
            continue;
        }
        span_buf.push_back(input[i]);
        ++i;
    }
    flush_span();
    if (!cur_line.spans.empty() || out.empty()) {
        out.push_back(std::move(cur_line));
    }
    return out;
}

std::vector<Line> render_markdown_lines(std::string_view input) {
    std::vector<Line> lines;
    const auto raw_lines = split_lines_view(input);
    bool in_fence = false;
    std::string fence_delim;
    for (std::string_view raw : raw_lines) {
        if (const auto fence_len = fence_marker_len(raw)) {
            const std::string_view trimmed = text_util::trim_start(raw);
            const char fence_ch = trimmed[0];
            const std::string marker(fence_len.value(), fence_ch);
            if (!in_fence) {
                in_fence = true;
                fence_delim = marker;
                continue;
            }
            if (fence_ch == fence_delim[0] && fence_len.value() >= fence_delim.size()) {
                in_fence = false;
                fence_delim.clear();
                continue;
            }
        }
        if (in_fence) {
            Style code_style = Style{}.with_fg(Color::light_cyan());
            lines.push_back(Line::styled("  " + std::string(raw), code_style));
            continue;
        }
        const std::string_view content = text_util::trim_end(raw);
        if (content.empty()) {
            lines.push_back(Line::raw(""));
            continue;
        }
        if (content.starts_with("# ")) {
            lines.push_back(Line::styled(std::string(content.substr(2)), Style{}.bold().with_fg(Color::yellow())));
        } else if (content.starts_with("## ")) {
            lines.push_back(Line::styled(std::string(content.substr(3)), Style{}.bold().with_fg(Color::light_blue())));
        } else if (content.starts_with("### ")) {
            lines.push_back(Line::styled(std::string(content.substr(4)), Style{}.bold().with_fg(Color::cyan())));
        } else if (content.starts_with("- ") || content.starts_with("* ")) {
            auto spans = parse_inline_markdown(content.substr(2), Style{});
            spans.insert(spans.begin(), Span::raw("• "));
            lines.push_back(Line::from_spans(std::move(spans)));
        } else {
            lines.push_back(Line::from_spans(parse_inline_markdown(content, Style{})));
        }
    }
    return lines;
}

std::vector<Line> render_message_lines(std::string_view msg, bool show_thought) {
    std::vector<Line> chat_lines;
    const auto [msg_style_val, has_special_style] = message_style(msg);
    if (!has_special_style && msg.find("```") != std::string_view::npos) {
        auto [thought_opt, content] = extract_thought_and_content(msg);
        if (show_thought && thought_opt.has_value()) {
            for (std::string_view line : split_lines_view(*thought_opt)) {
                const std::string cleaned = format_terminal_math(text_util::trim(line));
                if (!cleaned.empty()) {
                    chat_lines.push_back(Line::styled(cleaned, thought_style()));
                }
            }
        }
        if (!text_util::trim(content).empty()) {
            auto md = render_markdown_lines(content);
            chat_lines.insert(chat_lines.end(), md.begin(), md.end());
        }
        return chat_lines;
    }

    bool in_think = false;
    for (std::string_view raw_line : split_lines_view(msg)) {
        const std::string line = replace_tabs(raw_line);
        const auto segments = parse_line_segments(line, in_think);
        for (const auto& seg : segments) {
            if (seg.kind == LineSegmentKind::Think) {
                if (!show_thought) {
                    continue;
                }
                const std::string trimmed = trim_copy(seg.text);
                if (trimmed.empty()) {
                    chat_lines.push_back(Line::raw(""));
                    continue;
                }
                const std::string cleaned = format_terminal_math(trimmed);
                chat_lines.push_back(Line::styled(cleaned, thought_style()));
            } else {
                const std::string trimmed = trim_copy(seg.text);
                if (trimmed.empty()) {
                    chat_lines.push_back(Line::raw(""));
                    continue;
                }
                const std::string cleaned = format_terminal_math(trimmed);
                if (has_special_style) {
                    if (cleaned.find('\x1b') != std::string::npos) {
                        auto ansi = parse_ansi_lines(cleaned);
                        chat_lines.insert(chat_lines.end(), ansi.begin(), ansi.end());
                    } else {
                        chat_lines.push_back(Line::styled(cleaned, msg_style_val));
                    }
                } else if (trimmed.starts_with("[Tool Call] ") || trimmed.starts_with("[Tool Result] ")) {
                    if (cleaned.find('\x1b') != std::string::npos) {
                        auto ansi = parse_ansi_lines(cleaned);
                        chat_lines.insert(chat_lines.end(), ansi.begin(), ansi.end());
                    } else {
                        chat_lines.push_back(Line::styled(cleaned, theme::tool_call()));
                    }
                } else if (cleaned.find('\x1b') != std::string::npos) {
                    auto ansi = parse_ansi_lines(cleaned);
                    chat_lines.insert(chat_lines.end(), ansi.begin(), ansi.end());
                } else {
                    chat_lines.push_back(Line::styled(cleaned, Style{}));
                }
            }
        }
    }
    return chat_lines;
}

std::size_t wrapped_lines(std::string_view text, std::size_t width) {
    const auto raw_lines = split_lines_view(text);
    if (width == 0) {
        return raw_lines.size();
    }

    const std::size_t max_line_width = width;
    std::size_t total_lines = 0;

    for (std::string_view raw_line : raw_lines) {
        const std::string expanded = replace_tabs(raw_line);
        std::size_t trimmed_len = expanded.size();
        while (trimmed_len > 0 && expanded[trimmed_len - 1] == ' ') {
            --trimmed_len;
        }
        const std::string line = expanded.substr(0, trimmed_len);

        struct Sym {
            bool is_ws;
            std::size_t w;
        };
        std::vector<Sym> symbols;
        std::size_t p = 0;
        while (p < line.size()) {
            const char32_t cp = text_util::next_utf8_codepoint(line, p);
            const bool is_nbsp = (cp == 0x00A0);
            const bool is_zwsp = (cp == 0x200B);
            const bool is_ws = is_zwsp || (!is_nbsp && (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' ||
                                                         cp == 0x000B || cp == 0x000C || cp == 0x0085 || cp == 0x2028 || cp == 0x2029));
            const int w = text_util::codepoint_display_width(cp);
            const std::size_t sw = w > 0 ? static_cast<std::size_t>(w) : 0;
            if (sw > max_line_width) {
                continue;
            }
            symbols.push_back({is_ws, sw});
        }

        std::size_t wrapped_count = 0;
        bool pending_line_empty = true;
        std::size_t line_width = 0;
        std::size_t pending_word_width = 0;
        std::size_t pending_word_len = 0;
        std::deque<std::size_t> pending_ws;
        std::size_t ws_width = 0;
        bool non_ws_prev = false;

        for (const Sym& sym : symbols) {
            const bool word_found = non_ws_prev && sym.is_ws;
            const bool untrimmed_overflow = pending_line_empty &&
                (pending_word_width + ws_width + sym.w > max_line_width);
            if (word_found || untrimmed_overflow) {
                line_width += ws_width;
                line_width += pending_word_width;
                pending_line_empty = false;
                pending_ws.clear();
                ws_width = 0;
                pending_word_width = 0;
                pending_word_len = 0;
            }

            const bool line_full = line_width >= max_line_width;
            const bool pending_word_overflow =
                sym.w > 0 && (line_width + ws_width + pending_word_width >= max_line_width);

            if (line_full || pending_word_overflow) {
                std::size_t remaining = max_line_width > line_width ? (max_line_width - line_width) : 0;
                ++wrapped_count;
                line_width = 0;
                pending_line_empty = true;
                while (!pending_ws.empty()) {
                    const std::size_t w = pending_ws.front();
                    if (w > remaining) {
                        break;
                    }
                    ws_width -= w;
                    remaining -= w;
                    pending_ws.pop_front();
                }
                if (sym.is_ws && pending_ws.empty()) {
                    continue;
                }
            }

            if (sym.is_ws) {
                ws_width += sym.w;
                pending_ws.push_back(sym.w);
            } else {
                pending_word_width += sym.w;
                ++pending_word_len;
            }
            non_ws_prev = !sym.is_ws;
        }

        bool final_pending_exists = false;
        if (pending_line_empty && pending_word_len == 0 && !pending_ws.empty()) {
            ++wrapped_count;
            final_pending_exists = true;
        }
        if (!final_pending_exists) {
            bool final_line_empty = pending_line_empty;
            if (!pending_line_empty || !pending_ws.empty()) {
                final_line_empty = false;
            }
            if (pending_word_len > 0) {
                final_line_empty = false;
            }
            if (!final_line_empty) {
                ++wrapped_count;
            }
        }
        if (wrapped_count == 0) {
            wrapped_count = 1;
        }
        total_lines += wrapped_count;
    }
    return total_lines;
}

std::size_t count_wrapped_rendered_lines(const std::vector<Line>& lines, std::size_t width) {
    std::size_t total = 0;
    for (const auto& line : lines) {
        std::size_t line_len = 0;
        bool has_tab_or_nl = false;
        for (const auto& sp : line.spans) {
            line_len += text_util::display_width(sp.content);
            if (sp.content.find('\t') != std::string::npos || sp.content.find('\n') != std::string::npos) {
                has_tab_or_nl = true;
            }
        }
        if (line_len == 0 || (width > 0 && line_len <= width && !has_tab_or_nl)) {
            total += 1;
        } else if (line.spans.size() == 1) {
            total += std::max<std::size_t>(wrapped_lines(line.spans[0].content, width), 1);
        } else {
            std::string joined;
            for (const auto& sp : line.spans) {
                joined.append(sp.content);
            }
            total += std::max<std::size_t>(wrapped_lines(joined, width), 1);
        }
    }
    return total;
}

std::optional<std::size_t> visual_line_offset_of_first_pending(std::string_view text, std::size_t width) {
    const auto target = plan_parse::first_unchecked_line_index(text);
    if (!target.has_value()) {
        return std::nullopt;
    }
    const auto raw_lines = split_lines_view(text);
    std::size_t visual_offset = 0;
    for (std::size_t idx = 0; idx < raw_lines.size(); ++idx) {
        if (idx == *target) {
            return visual_offset;
        }
        visual_offset += std::max<std::size_t>(wrapped_lines(raw_lines[idx], width), 1);
    }
    return std::nullopt;
}

std::string_view clean_task_id(std::string_view tid) {
    return task_id::normalize_task_id_ref(tid);
}

std::optional<std::string> extract_plan_line_task_id(std::string_view line) {
    return plan_parse::task_id_of_line(line);
}

bool line_matches_task_id(std::string_view line, std::string_view task_id) {
    return plan_parse::line_matches_task_id(line, task_id);
}

std::optional<std::size_t> visual_line_offset_of_task(std::string_view text,
                                                     std::string_view task_id,
                                                     std::size_t width) {
    const std::string_view clean_tid = clean_task_id(task_id);
    if (clean_tid.empty()) {
        return std::nullopt;
    }
    const auto raw_lines = split_lines_view(text);
    std::size_t visual_offset = 0;
    std::optional<std::size_t> candidate_offset;

    for (std::string_view raw_line : raw_lines) {
        if (line_matches_task_id(raw_line, clean_tid)) {
            if (plan_parse::parse_task_line(raw_line).has_value()) {
                return visual_offset;
            }
            if (!candidate_offset.has_value()) {
                candidate_offset = visual_offset;
            }
        }
        visual_offset += std::max<std::size_t>(wrapped_lines(raw_line, width), 1);
    }
    return candidate_offset;
}

std::vector<std::string> extract_complete_sentences(std::string& buffer) {
    std::vector<std::string> sentences;
    while (true) {
        std::optional<std::pair<std::size_t, std::size_t>> split_idx;
        const std::size_t len = buffer.size();

        for (std::size_t i = 0; i < len; ++i) {
            const char c = buffer[i];
            if (c == '\n') {
                std::size_t next_start = i + 1;
                while (next_start < len && buffer[next_start] == '\n') {
                    ++next_start;
                }
                split_idx = std::make_pair(next_start, next_start);
                break;
            }
            if ((c == '.' || c == '!' || c == '?') && i + 1 < len) {
                const char next = buffer[i + 1];
                if (next == ' ' || next == '\t' || next == '\n') {
                    std::size_t end_punc = i;
                    while (end_punc + 1 < len &&
                           (buffer[end_punc + 1] == '.' || buffer[end_punc + 1] == '!' || buffer[end_punc + 1] == '?')) {
                        ++end_punc;
                    }
                    if (end_punc + 1 < len &&
                        (buffer[end_punc + 1] == ' ' || buffer[end_punc + 1] == '\t' || buffer[end_punc + 1] == '\n')) {
                        std::size_t next_start = end_punc + 1;
                        while (next_start < len &&
                               (buffer[next_start] == ' ' || buffer[next_start] == '\t' || buffer[next_start] == '\n')) {
                            ++next_start;
                        }
                        split_idx = std::make_pair(next_start, next_start);
                        break;
                    }
                }
            }
        }

        if (split_idx.has_value()) {
            const auto [cut_end, next_start] = *split_idx;
            std::string sentence = buffer.substr(0, cut_end);
            buffer.erase(0, next_start);
            if (!sentence.empty()) {
                sentences.push_back(std::move(sentence));
            }
        } else {
            break;
        }
    }
    return sentences;
}

std::pair<std::optional<std::string>, std::string> extract_thought_and_content(std::string_view msg) {
    std::string thought;
    std::string content;
    bool in_think = false;

    for (std::string_view raw_line : split_lines_view(msg)) {
        const std::string line = replace_tabs(raw_line);
        const auto segments = parse_line_segments(line, in_think);
        for (const auto& seg : segments) {
            if (seg.kind == LineSegmentKind::Think) {
                thought.append(seg.text);
                thought.push_back('\n');
            } else {
                content.append(seg.text);
                content.push_back('\n');
            }
        }
    }
    const std::string_view trimmed_t = text_util::trim(thought);
    std::optional<std::string> thought_opt;
    if (!trimmed_t.empty()) {
        thought_opt = std::string(trimmed_t);
    }
    return {std::move(thought_opt), std::move(content)};
}

} // namespace marmel::ui::tui

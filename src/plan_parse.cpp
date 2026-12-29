// SPDX-License-Identifier: AGPL-3.0-only
// Single owner of the execution-plan task-line grammar, checkbox check-off
// rewriter, validation directive parser, and role-hint extractor.
// Rust origin: src/plan_parse.rs.

#include "marmel/plan_parse.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/regex_util.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"

namespace marmel::plan_parse {

namespace {

bool is_ascii_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

bool is_ascii_alnum(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool is_ascii_x(char c) noexcept {
    return c == 'x' || c == 'X';
}

bool is_hspace(char c) noexcept {
    return c == ' ' || c == '\t';
}

bool is_unicode_ws_cp(char32_t cp) noexcept {
    if (cp == U' ' || (cp >= U'\t' && cp <= U'\r') || cp == U'\u0085') {
        return true;
    }
    return cp == 0x00A0 || cp == 0x1680 ||
           (cp >= 0x2000 && cp <= 0x200A) ||
           cp == 0x2028 || cp == 0x2029 ||
           cp == 0x202F || cp == 0x205F || cp == 0x3000;
}

std::string_view trim_start_ws(std::string_view s) noexcept {
    std::size_t start = 0;
    while (start < s.size()) {
        std::size_t tmp = start;
        const char32_t cp = text_util::next_utf8_codepoint(s, tmp);
        if (!is_unicode_ws_cp(cp)) {
            break;
        }
        start = tmp;
    }
    return s.substr(start);
}

std::string_view trim_end_ws(std::string_view s) noexcept {
    std::size_t end = s.size();
    while (end > 0) {
        std::size_t cp_start = end - 1;
        while (cp_start > 0 && (static_cast<unsigned char>(s[cp_start]) & 0xC0) == 0x80) {
            --cp_start;
        }
        std::size_t adv = cp_start;
        const char32_t cp = text_util::next_utf8_codepoint(s, adv);
        if (!is_unicode_ws_cp(cp)) {
            break;
        }
        end = cp_start;
    }
    return s.substr(0, end);
}

std::string_view trim_ws(std::string_view s) noexcept {
    s = trim_start_ws(s);
    return trim_end_ws(s);
}

bool ends_with(std::string_view s, std::string_view suffix) noexcept {
    return s.size() >= suffix.size() &&
           s.substr(s.size() - suffix.size()) == suffix;
}

bool starts_with(std::string_view s, std::string_view prefix) noexcept {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// Mirror of static TASK_LINE_HEAD_RE:
// ^[ \t]*(?:>[ \t]*)*(?:[-*+]|\d+[.)])?[ \t]*(\[[ \t]*(?:[xX])?[ \t]*\]|\([ \t]*(?:[xX])?[ \t]*\))
// Returns the byte span [start, end) of capture group 1 (the checkbox token).
std::optional<std::pair<std::size_t, std::size_t>> match_task_line_head(std::string_view line) {
    std::size_t i = 0;
    const std::size_t n = line.size();

    while (i < n && is_hspace(line[i])) {
        ++i;
    }

    // (?:>[ \t]*)*
    while (i < n && line[i] == '>') {
        ++i;
        while (i < n && is_hspace(line[i])) {
            ++i;
        }
    }

    // (?:[-*+]|\d+[.)])?
    if (i < n) {
        if (line[i] == '-' || line[i] == '*' || line[i] == '+') {
            ++i;
        } else if (is_ascii_digit(line[i])) {
            std::size_t save = i;
            while (i < n && is_ascii_digit(line[i])) {
                ++i;
            }
            if (i < n && (line[i] == '.' || line[i] == ')')) {
                ++i;
            } else {
                i = save;
            }
        }
    }

    while (i < n && is_hspace(line[i])) {
        ++i;
    }

    if (i >= n) {
        return std::nullopt;
    }

    auto scan_box = [&](char open, char close) -> std::optional<std::size_t> {
        if (line[i] != open) {
            return std::nullopt;
        }
        std::size_t j = i + 1;
        while (j < n && is_hspace(line[j])) {
            ++j;
        }
        if (j < n && is_ascii_x(line[j])) {
            ++j;
        }
        while (j < n && is_hspace(line[j])) {
            ++j;
        }
        if (j < n && line[j] == close) {
            return j + 1;
        }
        return std::nullopt;
    };

    if (auto end = scan_box('[', ']')) {
        return std::make_pair(i, *end);
    }
    if (auto end = scan_box('(', ')')) {
        return std::make_pair(i, *end);
    }
    return std::nullopt;
}

bool is_id_decoration(char c) noexcept {
    return c == ' ' || c == '\t' || c == '[' || c == '(' || c == '*' ||
           c == '_' || c == '`' || c == '"' || c == '\'';
}

// Extract a task-id token sitting directly after a checkbox, skipping markdown decoration.
// Returns (rel_start, token, rel_end) where rel_start/rel_end are byte offsets relative to `text`.
struct LeadingTaskId {
    std::size_t start = 0;
    std::string_view token;
    std::size_t end = 0;
};

std::optional<LeadingTaskId> leading_task_id_token(std::string_view text) {
    std::size_t offset = 0;
    std::size_t openers = 0;
    while (offset < text.size()) {
        const char c = text[offset];
        if (c == '[' || c == '(') {
            ++openers;
            ++offset;
        } else if (is_id_decoration(c)) {
            ++offset;
        } else {
            break;
        }
    }
    const std::string_view tail = text.substr(offset);
    std::size_t len = 0;
    while (len < tail.size()) {
        const char b = tail[len];
        if (is_ascii_alnum(b) || b == '-' || b == '_') {
            ++len;
        } else {
            break;
        }
    }
    if (len == 0) {
        return std::nullopt;
    }
    std::size_t end = offset + len;
    std::size_t closers_left = openers;
    while (end < text.size()) {
        const char ch = text[end];
        if ((ch == ']' || ch == ')') && closers_left > 0) {
            --closers_left;
            ++end;
        } else if (ch == '*' || ch == '_' || ch == '`' || ch == '"' || ch == '\'') {
            ++end;
        } else {
            break;
        }
    }
    return LeadingTaskId{offset, text.substr(offset, len), end};
}

// Byte index of the `(` balancing the trailing `)` of `text`, nesting-aware.
std::optional<std::size_t> matching_open_paren(std::string_view text) {
    std::size_t depth = 0;
    for (std::size_t i = text.size(); i > 0; --i) {
        const char byte = text[i - 1];
        if (byte == ')') {
            ++depth;
        } else if (byte == '(' && depth > 0) {
            --depth;
            if (depth == 0) {
                return i - 1;
            }
        }
    }
    return std::nullopt;
}

// Split string_view on '\n', stripping one trailing '\r' per line (Rust `str::lines()`).
std::vector<std::string_view> rust_lines(std::string_view text) {
    std::vector<std::string_view> out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        std::string_view line;
        if (nl == std::string_view::npos) {
            line = text.substr(pos);
            pos = text.size();
        } else {
            line = text.substr(pos, nl - pos);
            pos = nl + 1;
        }
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        out.push_back(line);
    }
    return out;
}

std::optional<std::pair<char, std::size_t>> fence_delimiter(std::string_view line) {
    std::string_view trimmed = trim_start_ws(line);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    const char first = trimmed.front();
    if (first != '`' && first != '~') {
        return std::nullopt;
    }
    std::size_t run = 0;
    while (run < trimmed.size() && trimmed[run] == first) {
        ++run;
    }
    if (run < 3) {
        return std::nullopt;
    }
    return std::make_pair(first, run);
}

enum class FenceState {
    Outside,
    Inside,
};

struct ScannableLine {
    std::size_t index = 0;
    std::string_view text;
};

std::vector<ScannableLine> scannable_lines(std::string_view text) {
    std::vector<ScannableLine> kept;
    FenceState state = FenceState::Outside;
    char fence_ch = 0;
    std::size_t fence_len = 0;

    const auto lines = rust_lines(text);
    for (std::size_t idx = 0; idx < lines.size(); ++idx) {
        const std::string_view line = lines[idx];
        if (state == FenceState::Outside) {
            if (auto delim = fence_delimiter(line)) {
                state = FenceState::Inside;
                fence_ch = delim->first;
                fence_len = delim->second;
            } else {
                kept.push_back(ScannableLine{idx, line});
            }
        } else {
            if (auto delim = fence_delimiter(line)) {
                if (delim->first == fence_ch && delim->second >= fence_len) {
                    state = FenceState::Outside;
                }
            }
        }
    }
    return kept;
}

} // namespace

ValidationDirective parse_validation_directive(std::string_view token) {
    const std::string lowered = to_lower_ascii(trim_ws(token));
    if (lowered == "validate") {
        return ValidationDirective::Validate;
    }
    if (lowered == "no-validate") {
        return ValidationDirective::NoValidate;
    }
    return ValidationDirective::Auto;
}

std::optional<std::string> TaskLine::checked_line() const {
    if (is_completed()) {
        return std::nullopt;
    }
    const std::size_t start = checkbox_span.first;
    const std::size_t end = checkbox_span.second;
    if (start > end || end > raw.size()) {
        return std::nullopt;
    }
    const std::string_view box_text(raw.data() + start, end - start);
    const std::string_view replacement = (!box_text.empty() && box_text.front() == '(') ? "(x)" : "[x]";
    std::string out;
    out.reserve(raw.size() + 1);
    out.append(raw, 0, start);
    out.append(replacement);
    out.append(raw, end, raw.size() - end);
    return out;
}

bool is_task_id_token(std::string_view raw) {
    if (raw.size() < 3) {
        return false;
    }
    const char t0 = raw[0];
    if (t0 != 't' && t0 != 'T') {
        return false;
    }
    if (raw[1] != '-') {
        return false;
    }
    for (std::size_t i = 2; i < raw.size(); ++i) {
        const char b = raw[i];
        if (!(is_ascii_alnum(b) || b == '-' || b == '_')) {
            return false;
        }
    }
    return true;
}

std::optional<std::string> find_task_id_token(std::string_view text) {
    // Regex: (?i)(?:^|[^A-Za-z0-9_-])(t-[A-Za-z0-9_-]+)
    const std::size_t n = text.size();
    for (std::size_t i = 0; i < n; ++i) {
        const bool boundary = (i == 0) ||
            !(is_ascii_alnum(text[i - 1]) || text[i - 1] == '_' || text[i - 1] == '-');
        if (!boundary) {
            continue;
        }
        if ((text[i] == 't' || text[i] == 'T') && i + 2 < n && text[i + 1] == '-') {
            std::size_t j = i + 2;
            while (j < n && (is_ascii_alnum(text[j]) || text[j] == '-' || text[j] == '_')) {
                ++j;
            }
            if (j > i + 2) {
                return std::string(text.substr(i, j - i));
            }
        }
    }
    return std::nullopt;
}

bool task_id_eq(std::string_view a, std::string_view b) {
    const std::string_view left = task_id::normalize_task_id_ref(a);
    const std::string_view right = task_id::normalize_task_id_ref(b);
    if (left.empty() || right.empty()) {
        return false;
    }
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t i = 0; i < left.size(); ++i) {
        char la = left[i];
        char rb = right[i];
        if (la >= 'A' && la <= 'Z') la = static_cast<char>(la - 'A' + 'a');
        if (rb >= 'A' && rb <= 'Z') rb = static_cast<char>(rb - 'A' + 'a');
        if (la != rb) {
            return false;
        }
    }
    return true;
}

std::optional<TaskLine> parse_task_line(std::string_view line) {
    return parse_task_line_at(line, 0);
}

std::optional<TaskLine> parse_task_line_at(std::string_view line, std::size_t line_number) {
    const auto span = match_task_line_head(line);
    if (!span.has_value()) {
        return std::nullopt;
    }
    const std::size_t box_start = span->first;
    const std::size_t box_end = span->second;
    const std::string_view box_text = line.substr(box_start, box_end - box_start);
    std::string_view inner;
    if (box_text.size() >= 2) {
        inner = box_text.substr(1, box_text.size() - 2);
    }
    const CheckboxState checkbox =
        text_util::eq_ignore_ascii_case(trim_ws(inner), "x")
            ? CheckboxState::Checked
            : CheckboxState::Unchecked;

    const std::string_view rest = line.substr(box_end);
    std::optional<std::string> task_id;
    std::optional<std::pair<std::size_t, std::size_t>> id_span;
    std::string_view description = trim_ws(rest);

    if (auto lead = leading_task_id_token(rest)) {
        if (is_task_id_token(lead->token)) {
            const std::size_t abs_start = box_end + lead->start;
            task_id = std::string(task_id::normalize_task_id_ref(lead->token));
            id_span = std::make_pair(abs_start, abs_start + lead->token.size());
            description = trim_ws(rest.substr(lead->end));
        }
    }

    auto [description_body, validation_directive] = split_validation_directive(description);
    auto [final_body, role_hint] = split_role_hint(description_body);

    TaskLine out;
    out.checkbox = checkbox;
    out.task_id = std::move(task_id);
    out.checkbox_span = std::make_pair(box_start, box_end);
    out.id_span = id_span;
    out.description = std::string(description);
    out.description_body = std::move(final_body);
    out.role_hint = std::move(role_hint);
    out.validation_directive = validation_directive;
    out.line_number = line_number;
    out.raw = std::string(line);
    return out;
}

std::vector<TaskLine> parse_tasks(std::string_view text) {
    std::vector<TaskLine> out;
    for (const auto& sl : scannable_lines(text)) {
        if (auto parsed = parse_task_line_at(sl.text, sl.index)) {
            out.push_back(std::move(*parsed));
        }
    }
    return out;
}

std::vector<std::string> unchecked_task_ids(std::string_view text) {
    std::vector<std::string> out;
    for (auto& task : parse_tasks(text)) {
        if (task.is_pending() && task.task_id.has_value()) {
            out.push_back(std::move(*task.task_id));
        }
    }
    return out;
}

std::vector<std::string> all_task_ids(std::string_view text) {
    std::vector<std::string> out;
    for (auto& task : parse_tasks(text)) {
        if (task.task_id.has_value()) {
            out.push_back(std::move(*task.task_id));
        }
    }
    return out;
}

std::vector<TaskLine> pending_lines(std::string_view text) {
    std::vector<TaskLine> out;
    for (auto& task : parse_tasks(text)) {
        if (task.is_pending()) {
            out.push_back(std::move(task));
        }
    }
    return out;
}

std::vector<TaskLine> completed_lines(std::string_view text) {
    std::vector<TaskLine> out;
    for (auto& task : parse_tasks(text)) {
        if (task.is_completed()) {
            out.push_back(std::move(task));
        }
    }
    return out;
}

std::optional<TaskLine> find_task_line(std::string_view text, std::string_view target_id) {
    if (task_id::normalize_task_id_ref(target_id).empty()) {
        return std::nullopt;
    }
    for (auto& task : parse_tasks(text)) {
        if (task.task_id.has_value() && task_id_eq(*task.task_id, target_id)) {
            return std::move(task);
        }
    }
    return std::nullopt;
}

bool is_pending_task(std::string_view text, std::string_view target_id) {
    const auto task = find_task_line(text, target_id);
    return task.has_value() && task->is_pending();
}

bool is_checked_task(std::string_view text, std::string_view target_id) {
    const auto task = find_task_line(text, target_id);
    return task.has_value() && task->is_completed();
}

std::optional<std::size_t> first_unchecked_line_index(std::string_view text) {
    for (const auto& sl : scannable_lines(text)) {
        if (auto parsed = parse_task_line_at(sl.text, sl.index)) {
            if (parsed->is_pending()) {
                return sl.index;
            }
        }
    }
    return std::nullopt;
}

std::optional<std::string> check_off_line(std::string_view line, std::string_view target_id) {
    const auto task = parse_task_line(line);
    if (!task.has_value() || task->is_completed()) {
        return std::nullopt;
    }
    if (!task->task_id.has_value()) {
        return std::nullopt;
    }
    if (!task_id_eq(*task->task_id, target_id)) {
        return std::nullopt;
    }
    return task->checked_line();
}

std::pair<std::string, bool> check_off_content(std::string_view content, std::string_view target_id) {
    std::vector<std::size_t> scannable;
    for (const auto& sl : scannable_lines(content)) {
        scannable.push_back(sl.index);
    }

    bool flipped = false;
    std::string updated;
    updated.reserve(content.size());

    std::size_t pos = 0;
    std::size_t idx = 0;
    while (pos < content.size()) {
        const std::size_t nl = content.find('\n', pos);
        std::string_view chunk;
        if (nl == std::string_view::npos) {
            chunk = content.substr(pos);
            pos = content.size();
        } else {
            chunk = content.substr(pos, nl - pos + 1);
            pos = nl + 1;
        }

        std::string_view body = chunk;
        std::string_view eol;
        if (!body.empty() && body.back() == '\n') {
            body.remove_suffix(1);
            if (!body.empty() && body.back() == '\r') {
                body.remove_suffix(1);
                eol = "\r\n";
            } else {
                eol = "\n";
            }
        }

        const bool is_scannable = std::binary_search(scannable.begin(), scannable.end(), idx);
        if (!flipped && is_scannable) {
            if (auto rewritten = check_off_line(body, target_id)) {
                flipped = true;
                updated.append(*rewritten);
                updated.append(eol);
                ++idx;
                continue;
            }
        }
        updated.append(body);
        updated.append(eol);
        ++idx;
    }

    if (flipped) {
        return {std::move(updated), true};
    }
    return {std::string(content), false};
}

std::string normalize_newlines(std::string_view text) {
    if (text.find('\r') == std::string_view::npos) {
        return std::string(text);
    }
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') {
                ++i;
            }
            out.push_back('\n');
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

std::optional<std::string> task_id_of_line(std::string_view line) {
    const auto task = parse_task_line(line);
    if (!task.has_value()) {
        return std::nullopt;
    }
    if (task->task_id.has_value()) {
        return to_lower_ascii(*task->task_id);
    }
    if (auto tok = find_task_id_token(line)) {
        return to_lower_ascii(task_id::normalize_task_id_ref(*tok));
    }
    return std::nullopt;
}

namespace {

bool is_word_boundary_char(char c) noexcept {
    // ASCII boundary check matching `!c.is_alphanumeric() && c != '-' && c != '_'`.
    // Non-ASCII UTF-8 bytes (>= 0x80) are treated as non-alphanumeric only if
    // they do not form Unicode letters/numbers; for ASCII task-id grammar inputs this
    // matches Rust's behavior on ASCII boundaries.
    return !is_ascii_alnum(c) && c != '-' && c != '_';
}

} // namespace

bool line_matches_task_id(std::string_view line, std::string_view target_id) {
    const std::string_view clean_target = task_id::normalize_task_id_ref(target_id);
    if (clean_target.empty()) {
        return false;
    }
    const std::string target_lower = to_lower_ascii(clean_target);

    if (auto line_tid = task_id_of_line(line)) {
        return *line_tid == target_lower;
    }

    const std::string line_lower = to_lower_ascii(line);
    std::size_t search_start = 0;
    while (search_start < line_lower.size()) {
        const std::size_t found = line_lower.find(target_lower, search_start);
        if (found == std::string::npos) {
            break;
        }
        const std::size_t abs_pos = found;
        const std::size_t after_pos = abs_pos + target_lower.size();

        // Check codepoint before abs_pos and after after_pos.
        bool before_ok = true;
        if (abs_pos > 0) {
            std::size_t p = abs_pos - 1;
            while (p > 0 && (static_cast<unsigned char>(line_lower[p]) & 0xC0) == 0x80) {
                --p;
            }
            std::size_t adv = p;
            const char32_t cp = text_util::next_utf8_codepoint(line_lower, adv);
            before_ok = (cp <= 0x7F) && is_word_boundary_char(static_cast<char>(cp));
        }
        bool after_ok = true;
        if (after_pos < line_lower.size()) {
            std::size_t adv = after_pos;
            const char32_t cp = text_util::next_utf8_codepoint(line_lower, adv);
            after_ok = (cp <= 0x7F) && is_word_boundary_char(static_cast<char>(cp));
        }

        if (before_ok && after_ok) {
            return true;
        }
        search_start = after_pos;
    }
    return false;
}

bool has_unchecked_box(std::string_view text) {
    for (const auto& task : parse_tasks(text)) {
        if (task.is_pending()) {
            return true;
        }
    }
    return false;
}

bool has_checked_box(std::string_view text) {
    for (const auto& task : parse_tasks(text)) {
        if (task.is_completed()) {
            return true;
        }
    }
    return false;
}

std::string_view strip_list_marker(std::string_view line) {
    std::size_t i = 0;
    while (i < line.size()) {
        const char c = line[i];
        if (c == '-' || c == '*' || c == '+' || c == '>' || c == '|' ||
            c == ' ' || c == '.' || is_ascii_digit(c)) {
            ++i;
        } else {
            break;
        }
    }
    return trim_ws(line.substr(i));
}

bool is_known_role_archetype(std::string_view token) {
    return agents::agent_from_str(token).has_value();
}

std::pair<std::string, std::optional<std::string>> split_role_hint(std::string_view description) {
    const std::string_view text = trim_ws(description);
    if (!ends_with(text, ")")) {
        return {std::string(text), std::nullopt};
    }
    const std::size_t close = text.size() - 1;
    const auto open = matching_open_paren(text);
    if (!open.has_value()) {
        return {std::string(text), std::nullopt};
    }
    const std::string_view candidate = trim_ws(text.substr(*open + 1, close - (*open + 1)));
    if (!is_known_role_archetype(candidate)) {
        return {std::string(text), std::nullopt};
    }
    return {std::string(trim_ws(text.substr(0, *open))), to_lower_ascii(candidate)};
}

std::pair<std::string, ValidationDirective> split_validation_directive(std::string_view description) {
    const std::string_view text = trim_ws(description);

    std::vector<std::pair<std::size_t, std::size_t>> groups;
    std::size_t end = text.size();
    while (end > 0 && ends_with(text.substr(0, end), ")")) {
        const auto open = matching_open_paren(text.substr(0, end));
        if (!open.has_value()) {
            break;
        }
        groups.emplace_back(*open, end);
        end = trim_end_ws(text.substr(0, *open)).size();
    }

    const std::pair<std::size_t, std::size_t>* cand_ptr = nullptr;
    std::size_t cand_count = 0;
    if (groups.size() == 1) {
        cand_ptr = groups.data();
        cand_count = 1;
    } else if (groups.size() > 1) {
        cand_ptr = groups.data() + 1;
        cand_count = groups.size() - 1;
    }

    for (std::size_t i = 0; i < cand_count; ++i) {
        const auto [open, close] = cand_ptr[i];
        const ValidationDirective directive =
            parse_validation_directive(text.substr(open + 1, (close - 1) - (open + 1)));
        if (is_auto(directive)) {
            continue;
        }
        const std::string_view before = trim_end_ws(text.substr(0, open));
        const std::string_view after = trim_start_ws(text.substr(close));
        std::string body;
        if (before.empty() && after.empty()) {
            body = "";
        } else if (before.empty()) {
            body = std::string(after);
        } else if (after.empty()) {
            body = std::string(before);
        } else {
            body.reserve(before.size() + 1 + after.size());
            body.append(before);
            body.push_back(' ');
            body.append(after);
        }
        return {std::move(body), directive};
    }
    return {std::string(text), ValidationDirective::Auto};
}

} // namespace marmel::plan_parse

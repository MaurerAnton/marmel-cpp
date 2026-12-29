// SPDX-License-Identifier: AGPL-3.0-only
// Canonical task-identifier normalization and validation.
// Rust origin: src/task_id.rs.

#include "marmel/task_id.hpp"

#include <cstdint>
#include <string>
#include <vector>

#include "marmel/text_util.hpp"

namespace marmel::task_id {

namespace {

bool is_decoration(char c) noexcept {
    return c == '[' || c == ']' || c == '(' || c == ')' || c == '"' || c == '\'';
}

bool is_unicode_whitespace(char32_t ch) noexcept {
    if (ch == U' ' || (ch >= U'\t' && ch <= U'\r') || ch == U'\u0085') {
        return true;
    }
    if (ch >= 0xA0 && ch <= 0xD7FF) {
        return ch == 0x00A0 || ch == 0x1680 ||
               (ch >= 0x2000 && ch <= 0x200A) ||
               ch == 0x2028 || ch == 0x2029 ||
               ch == 0x202F || ch == 0x205F || ch == 0x3000;
    }
    return false;
}

bool is_unicode_control(char32_t ch) noexcept {
    return ch <= 0x1F || (ch >= 0x7F && ch <= 0x9F);
}

bool is_ascii_alphanumeric(char32_t ch) noexcept {
    return (ch >= U'0' && ch <= U'9') ||
           (ch >= U'A' && ch <= U'Z') ||
           (ch >= U'a' && ch <= U'z');
}

std::string encode_utf8(char32_t cp) {
    std::string out;
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return out;
}

std::string format_debug_char(char32_t ch) {
    switch (ch) {
        case U'\0': return "'\\0'";
        case U'\t': return "'\\t'";
        case U'\n': return "'\\n'";
        case U'\r': return "'\\r'";
        case U'\\': return "'\\\\'";
        case U'\'': return "'\\''";
        default: break;
    }
    if (ch < 0x20 || (ch >= 0x7F && ch <= 0x9F)) {
        std::string out = "'\\u{";
        const char* hex = "0123456789abcdef";
        char32_t v = ch;
        std::string digits;
        if (v == 0) {
            digits.push_back('0');
        } else {
            while (v > 0) {
                digits.push_back(hex[v & 0xF]);
                v >>= 4;
            }
        }
        for (auto it = digits.rbegin(); it != digits.rend(); ++it) {
            out.push_back(*it);
        }
        out.push_back('}');
        out.push_back('\'');
        return out;
    }
    std::string out = "'";
    out.append(encode_utf8(ch));
    out.push_back('\'');
    return out;
}

std::vector<char32_t> decode_utf8_codepoints(std::string_view s) {
    std::vector<char32_t> out;
    out.reserve(s.size());
    std::size_t pos = 0;
    while (pos < s.size()) {
        out.push_back(text_util::next_utf8_codepoint(s, pos));
    }
    return out;
}

} // namespace

std::string TaskIdError::message() const {
    const std::string ch_str = format_debug_char(ch);
    switch (kind) {
        case TaskIdErrorKind::Empty:
            return "task id is empty";
        case TaskIdErrorKind::TooLong:
            return "task id is " + std::to_string(len) + " characters, above the " +
                   std::to_string(max) + "-character cap";
        case TaskIdErrorKind::PathSeparator:
            return "task id contains the path separator " + ch_str;
        case TaskIdErrorKind::DotDotSegment:
            return "task id contains a '..' segment";
        case TaskIdErrorKind::LeadingDot:
            return "task id starts with '.'";
        case TaskIdErrorKind::TrailingDot:
            return "task id ends with '.'";
        case TaskIdErrorKind::Whitespace:
            return "task id contains whitespace (" + ch_str + ")";
        case TaskIdErrorKind::ControlCharacter:
            return "task id contains the control character " + ch_str;
        case TaskIdErrorKind::NonAscii:
            return "task id contains the non-ASCII character " + ch_str;
        case TaskIdErrorKind::DisallowedCharacter:
            return "task id contains the disallowed character " + ch_str;
    }
    return "task id is invalid";
}

std::string_view normalize_task_id_ref(std::string_view raw) noexcept {
    std::string_view s = text_util::trim(raw);
    while (!s.empty() && is_decoration(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && is_decoration(s.back())) {
        s.remove_suffix(1);
    }
    return text_util::trim(s);
}

std::optional<std::string> normalize_task_id(std::string_view raw) {
    const std::string_view cleaned = normalize_task_id_ref(raw);
    if (cleaned.empty()) {
        return std::nullopt;
    }
    return std::string(cleaned);
}

TaskIdValidationResult validate_task_id(std::string_view id) {
    if (text_util::trim(id).empty()) {
        TaskIdValidationResult res;
        res.err = TaskIdError{TaskIdErrorKind::Empty, 0, MAX_TASK_ID_LEN, 0};
        return res;
    }

    const std::vector<char32_t> chars = decode_utf8_codepoints(id);
    if (chars.size() > MAX_TASK_ID_LEN) {
        TaskIdValidationResult res;
        res.err = TaskIdError{TaskIdErrorKind::TooLong, chars.size(), MAX_TASK_ID_LEN, 0};
        return res;
    }

    if (id.find("..") != std::string_view::npos) {
        TaskIdValidationResult res;
        res.err = TaskIdError{TaskIdErrorKind::DotDotSegment, 0, MAX_TASK_ID_LEN, 0};
        return res;
    }

    for (std::size_t idx = 0; idx < chars.size(); ++idx) {
        const char32_t ch = chars[idx];
        if (ch == U'/' || ch == U'\\') {
            TaskIdValidationResult res;
            res.err = TaskIdError{TaskIdErrorKind::PathSeparator, 0, MAX_TASK_ID_LEN, ch};
            return res;
        }
        if (is_unicode_whitespace(ch)) {
            TaskIdValidationResult res;
            res.err = TaskIdError{TaskIdErrorKind::Whitespace, 0, MAX_TASK_ID_LEN, ch};
            return res;
        }
        if (is_unicode_control(ch)) {
            TaskIdValidationResult res;
            res.err = TaskIdError{TaskIdErrorKind::ControlCharacter, 0, MAX_TASK_ID_LEN, ch};
            return res;
        }
        if (ch == U'.') {
            if (idx == 0) {
                TaskIdValidationResult res;
                res.err = TaskIdError{TaskIdErrorKind::LeadingDot, 0, MAX_TASK_ID_LEN, 0};
                return res;
            }
            if (idx + 1 == chars.size()) {
                TaskIdValidationResult res;
                res.err = TaskIdError{TaskIdErrorKind::TrailingDot, 0, MAX_TASK_ID_LEN, 0};
                return res;
            }
            continue;
        }
        if (ch > 0x7F) {
            TaskIdValidationResult res;
            res.err = TaskIdError{TaskIdErrorKind::NonAscii, 0, MAX_TASK_ID_LEN, ch};
            return res;
        }
        if (!(is_ascii_alphanumeric(ch) || ch == U'-' || ch == U'_')) {
            TaskIdValidationResult res;
            res.err = TaskIdError{TaskIdErrorKind::DisallowedCharacter, 0, MAX_TASK_ID_LEN, ch};
            return res;
        }
    }

    TaskIdValidationResult res;
    res.ok = id;
    return res;
}

std::optional<std::string> validate_task_id_owned(std::string_view id, TaskIdError* err_out) {
    const TaskIdValidationResult res = validate_task_id(id);
    if (res.is_ok()) {
        return std::string(*res.ok);
    }
    if (err_out != nullptr && res.err.has_value()) {
        *err_out = *res.err;
    }
    return std::nullopt;
}

} // namespace marmel::task_id

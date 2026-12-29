// SPDX-License-Identifier: AGPL-3.0-only
// Char-boundary-safe UTF-8 truncation, codepoint decoding, and Unicode
// terminal display width helpers.
// Rust origin: src/text_util.rs.

#include "marmel/text_util.hpp"

#include <algorithm>
#include <cctype>

namespace marmel::text_util {

namespace {

bool is_combining_or_zero_width(char32_t cp) noexcept {
    if (cp == 0) return true;
    if (cp == 0x200B || cp == 0x200C || cp == 0x200D || cp == 0xFEFF) return true;
    if (cp >= 0x0300 && cp <= 0x036F) return true;
    if (cp >= 0x1AB0 && cp <= 0x1AFF) return true;
    if (cp >= 0x1DC0 && cp <= 0x1DFF) return true;
    if (cp >= 0x20D0 && cp <= 0x20FF) return true;
    if (cp >= 0xFE00 && cp <= 0xFE0F) return true;
    if (cp >= 0xFE20 && cp <= 0xFE2F) return true;
    if (cp >= 0xE0100 && cp <= 0xE01EF) return true;
    return false;
}

bool is_wide_codepoint(char32_t cp) noexcept {
    if (cp >= 0x1100 &&
        (cp <= 0x115F || cp == 0x2329 || cp == 0x232A ||
         (cp >= 0x2E80 && cp <= 0xA4CF && cp != 0x303F) ||
         (cp >= 0xAC00 && cp <= 0xD7A3) ||
         (cp >= 0xF900 && cp <= 0xFAFF) ||
         (cp >= 0xFE10 && cp <= 0xFE19) ||
         (cp >= 0xFE30 && cp <= 0xFE6F) ||
         (cp >= 0xFF00 && cp <= 0xFF60) ||
         (cp >= 0xFFE0 && cp <= 0xFFE6) ||
         (cp >= 0x1F300 && cp <= 0x1FAFF) ||
         (cp >= 0x20000 && cp <= 0x2FFFD) ||
         (cp >= 0x30000 && cp <= 0x3FFFD))) {
        return true;
    }
    return false;
}

} // namespace

char32_t next_utf8_codepoint(std::string_view s, std::size_t& pos) noexcept {
    if (pos >= s.size()) return 0;
    unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80) {
        ++pos;
        return static_cast<char32_t>(b0);
    }
    if ((b0 & 0xE0) == 0xC0) {
        if (pos + 1 < s.size()) {
            unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
            if ((b1 & 0xC0) == 0x80) {
                char32_t cp = (static_cast<char32_t>(b0 & 0x1F) << 6) |
                              static_cast<char32_t>(b1 & 0x3F);
                if (cp >= 0x80) {
                    pos += 2;
                    return cp;
                }
            }
        }
        ++pos;
        return 0xFFFD;
    }
    if ((b0 & 0xF0) == 0xE0) {
        if (pos + 2 < s.size()) {
            unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
            unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
                char32_t cp = (static_cast<char32_t>(b0 & 0x0F) << 12) |
                              (static_cast<char32_t>(b1 & 0x3F) << 6) |
                              static_cast<char32_t>(b2 & 0x3F);
                if (cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF)) {
                    pos += 3;
                    return cp;
                }
            }
        }
        ++pos;
        return 0xFFFD;
    }
    if ((b0 & 0xF8) == 0xF0) {
        if (pos + 3 < s.size()) {
            unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
            unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
            unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
                char32_t cp = (static_cast<char32_t>(b0 & 0x07) << 18) |
                              (static_cast<char32_t>(b1 & 0x3F) << 12) |
                              (static_cast<char32_t>(b2 & 0x3F) << 6) |
                              static_cast<char32_t>(b3 & 0x3F);
                if (cp >= 0x10000 && cp <= 0x10FFFF) {
                    pos += 4;
                    return cp;
                }
            }
        }
        ++pos;
        return 0xFFFD;
    }
    ++pos;
    return 0xFFFD;
}

bool is_char_boundary(std::string_view s, std::size_t byte_index) noexcept {
    if (byte_index == 0 || byte_index == s.size()) return true;
    if (byte_index > s.size()) return false;
    unsigned char b = static_cast<unsigned char>(s[byte_index]);
    return (b & 0xC0) != 0x80;
}

std::size_t floor_char_boundary(std::string_view s, std::size_t byte_index) noexcept {
    if (byte_index >= s.size()) return s.size();
    while (byte_index > 0 && !is_char_boundary(s, byte_index)) {
        --byte_index;
    }
    return byte_index;
}

std::size_t utf8_char_count(std::string_view s) noexcept {
    std::size_t count = 0;
    std::size_t pos = 0;
    while (pos < s.size()) {
        (void)next_utf8_codepoint(s, pos);
        ++count;
    }
    return count;
}

bool is_valid_utf8(std::string_view s) noexcept {
    std::size_t pos = 0;
    while (pos < s.size()) {
        unsigned char b0 = static_cast<unsigned char>(s[pos]);
        if (b0 < 0x80) {
            ++pos;
        } else if ((b0 & 0xE0) == 0xC0) {
            if (pos + 1 >= s.size()) return false;
            unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
            if ((b1 & 0xC0) != 0x80) return false;
            char32_t cp = (static_cast<char32_t>(b0 & 0x1F) << 6) | (b1 & 0x3F);
            if (cp < 0x80) return false;
            pos += 2;
        } else if ((b0 & 0xF0) == 0xE0) {
            if (pos + 2 >= s.size()) return false;
            unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
            unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            char32_t cp = (static_cast<char32_t>(b0 & 0x0F) << 12) |
                          (static_cast<char32_t>(b1 & 0x3F) << 6) | (b2 & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
            pos += 3;
        } else if ((b0 & 0xF8) == 0xF0) {
            if (pos + 3 >= s.size()) return false;
            unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
            unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
            unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            char32_t cp = (static_cast<char32_t>(b0 & 0x07) << 18) |
                          (static_cast<char32_t>(b1 & 0x3F) << 12) |
                          (static_cast<char32_t>(b2 & 0x3F) << 6) | (b3 & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
            pos += 4;
        } else {
            return false;
        }
    }
    return true;
}

int codepoint_display_width(char32_t cp) noexcept {
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if (is_combining_or_zero_width(cp)) return 0;
    if (is_wide_codepoint(cp)) return 2;
    return 1;
}

std::size_t display_width(std::string_view s) noexcept {
    std::size_t w = 0;
    std::size_t pos = 0;
    while (pos < s.size()) {
        char32_t cp = next_utf8_codepoint(s, pos);
        w += static_cast<std::size_t>(codepoint_display_width(cp));
    }
    return w;
}

std::string_view truncate_chars(std::string_view s, std::size_t max_chars) noexcept {
    std::size_t pos = 0;
    std::size_t count = 0;
    while (pos < s.size() && count < max_chars) {
        (void)next_utf8_codepoint(s, pos);
        ++count;
    }
    return s.substr(0, pos);
}

std::string truncate_with_ellipsis(std::string_view s, std::size_t max_chars) {
    if (utf8_char_count(s) <= max_chars) {
        return std::string(s);
    }
    if (max_chars <= 3) {
        return std::string(max_chars, '.');
    }
    std::string out(truncate_chars(s, max_chars - 3));
    out.append("...");
    return out;
}

std::string_view truncate_display_width(std::string_view s, std::size_t max_cols) noexcept {
    std::size_t pos = 0;
    std::size_t cols = 0;
    while (pos < s.size()) {
        std::size_t prev = pos;
        char32_t cp = next_utf8_codepoint(s, pos);
        std::size_t w = static_cast<std::size_t>(codepoint_display_width(cp));
        if (cols + w > max_cols) {
            return s.substr(0, prev);
        }
        cols += w;
    }
    return s;
}

std::string to_ascii_lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c));
    }
    return out;
}

std::string to_ascii_upper(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(c >= 'a' && c <= 'z' ? c - ('a' - 'A') : c));
    }
    return out;
}

bool eq_ignore_ascii_case(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return true;
}

std::string_view trim_start(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    return s;
}

std::string_view trim_end(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

std::string_view trim(std::string_view s) noexcept {
    return trim_end(trim_start(s));
}

} // namespace marmel::text_util

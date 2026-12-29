// SPDX-License-Identifier: AGPL-3.0-only
// Char-boundary-safe UTF-8 truncation, codepoint iteration, and Unicode
// terminal display width helpers (East Asian Width + combining marks).
// Rust origin: src/text_util.rs + unicode-width / unicode-segmentation usage.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace marmel::text_util {

/// Decode next UTF-8 codepoint starting at `pos` (advances `pos`).
/// Returns U+FFFD for invalid byte sequences while advancing by at least 1 byte.
char32_t next_utf8_codepoint(std::string_view s, std::size_t& pos) noexcept;

/// True when `byte_index` lies on a valid UTF-8 character boundary of `s`.
bool is_char_boundary(std::string_view s, std::size_t byte_index) noexcept;

/// Largest valid UTF-8 char boundary <= `byte_index`.
std::size_t floor_char_boundary(std::string_view s, std::size_t byte_index) noexcept;

/// Count Unicode scalar values (chars) in UTF-8 string `s`.
std::size_t utf8_char_count(std::string_view s) noexcept;

/// Validate UTF-8 byte sequence strictly.
bool is_valid_utf8(std::string_view s) noexcept;

/// Terminal display width of one Unicode scalar value (0, 1, or 2 cells).
int codepoint_display_width(char32_t cp) noexcept;

/// Terminal display width of UTF-8 string `s`.
std::size_t display_width(std::string_view s) noexcept;

/// Return the prefix of `s` containing at most `max_chars` Unicode characters.
std::string_view truncate_chars(std::string_view s, std::size_t max_chars) noexcept;

/// Return `s` unchanged if it fits in `max_chars`, otherwise first `max_chars - 3`
/// chars + "..." so total char count <= max_chars (or "..." if max_chars < 3).
std::string truncate_with_ellipsis(std::string_view s, std::size_t max_chars);

/// Return prefix of `s` fitting within `max_cols` terminal display columns.
std::string_view truncate_display_width(std::string_view s, std::size_t max_cols) noexcept;

/// ASCII case-folding and whitespace helpers.
std::string to_ascii_lower(std::string_view s);
std::string to_ascii_upper(std::string_view s);
bool eq_ignore_ascii_case(std::string_view a, std::string_view b) noexcept;
std::string_view trim(std::string_view s) noexcept;
std::string_view trim_start(std::string_view s) noexcept;
std::string_view trim_end(std::string_view s) noexcept;

} // namespace marmel::text_util

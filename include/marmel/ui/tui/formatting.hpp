// SPDX-License-Identifier: AGPL-3.0-only
// TUI text formatting: think-tag segment parser, terminal math Unicode formatter,
// markdown & ANSI line renderers, word-wrap line counting, and plan task line lookup.
// Rust origin: src/ui/tui/formatting.rs.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/ui/tui/backend.hpp"

namespace marmel::ui::tui {

enum class LineSegmentKind {
    Normal,
    Think,
};

struct LineSegment {
    LineSegmentKind kind = LineSegmentKind::Normal;
    std::string text;
    bool operator==(const LineSegment& o) const = default;
};

std::pair<Style, bool> message_style(std::string_view msg);
Style thought_style();

std::vector<LineSegment> parse_line_segments(std::string_view line, bool& in_think);
std::string strip_think_tags(std::string_view line);

std::string format_terminal_math(std::string_view text);
std::string format_math_expr(std::string_view expr);

std::vector<Line> render_message_lines(std::string_view msg, bool show_thought);
std::size_t count_wrapped_rendered_lines(const std::vector<Line>& lines, std::size_t width);
std::size_t wrapped_lines(std::string_view text, std::size_t width);

std::optional<std::size_t> visual_line_offset_of_first_pending(std::string_view text, std::size_t width);
std::string_view clean_task_id(std::string_view tid);
std::optional<std::string> extract_plan_line_task_id(std::string_view line);
bool line_matches_task_id(std::string_view line, std::string_view task_id);
std::optional<std::size_t> visual_line_offset_of_task(std::string_view text,
                                                     std::string_view task_id,
                                                     std::size_t width);

std::vector<std::string> extract_complete_sentences(std::string& buffer);
std::vector<Line> parse_ansi_lines(std::string_view input);
std::vector<Line> render_markdown_lines(std::string_view input);
std::pair<std::optional<std::string>, std::string> extract_thought_and_content(std::string_view msg);

} // namespace marmel::ui::tui

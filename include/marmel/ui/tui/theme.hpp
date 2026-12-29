// SPDX-License-Identifier: AGPL-3.0-only
// TUI theme palette, glyph constants, and host/NO_COLOR detection.
// Rust origin: src/ui/tui/theme.rs.
#pragma once

#include <string_view>

#include "marmel/ui/tui/backend.hpp"

namespace marmel::ui::tui::theme {

inline constexpr std::string_view FOCUS_BADGE = "\u25cf"; // ●
inline constexpr std::string_view ELLIPSIS = "\u2026";    // …

bool no_color_enabled();

Style header_bar();
Style header_brand();
Style header_chip();
Style header_progress();
Style border_focused();
Style border_unfocused();
Style title_focused();
Style title_unfocused();
Style status_bar();
Style status_ok();
Style status_warn();
Style status_error();
Style status_active();
Style footer_key();
Style footer_label();
Style thought();
Style user_prefix();
Style assistant_prefix();
Style steer_prefix();
Style tool_call();
Style tool_result();
Style overlay_border();
Style overlay_title();
Style confirm_border();

} // namespace marmel::ui::tui::theme

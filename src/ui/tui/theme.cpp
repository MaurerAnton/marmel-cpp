// SPDX-License-Identifier: AGPL-3.0-only
// TUI theme palette, glyph constants, and host/NO_COLOR detection.
// Rust origin: src/ui/tui/theme.rs.

#include "marmel/ui/tui/theme.hpp"

#include <cstdlib>
#include <optional>
#include <string_view>

#include <unistd.h>

#include "marmel/text_util.hpp"

namespace marmel::ui::tui::theme {

namespace {

enum class Capability { Colour, Monochrome };

Capability resolve_capability() {
    static const Capability cached = []() {
        if (const char* no_color = std::getenv("NO_COLOR"); no_color != nullptr && no_color[0] != '\0') {
            return Capability::Monochrome;
        }
        const char* term_env = std::getenv("TERM");
        if (term_env != nullptr) {
            const std::string_view trimmed = text_util::trim(term_env);
            if (!trimmed.empty()) {
                if (text_util::eq_ignore_ascii_case(trimmed, "dumb")) {
                    return Capability::Monochrome;
                }
                return Capability::Colour;
            }
        }
        // Unix: absent/empty/whitespace TERM degrades to monochrome.
        return Capability::Monochrome;
    }();
    return cached;
}

Style degrade(Style s) {
    if (resolve_capability() == Capability::Colour) {
        return s;
    }
    Style out;
    out.mods = s.mods;
    return out;
}

Style fg(Color c) { return degrade(Style{}.with_fg(c)); }
Style fg_bold(Color c) { return degrade(Style{}.with_fg(c).bold()); }
Style band_chip(Color c) { return degrade(Style{}.with_fg(c).with_bg(Color::dark_gray())); }
Style surface_style() { return degrade(Style{}.with_bg(Color::dark_gray())); }

} // namespace

bool no_color_enabled() {
    return resolve_capability() == Capability::Monochrome;
}

Style header_bar() { return fg_bold(Color::cyan()); }
Style header_brand() { return fg_bold(Color::cyan()); }
Style header_chip() { return band_chip(Color::white()); }
Style header_progress() { return fg(Color::green()); }

Style border_focused() { return fg(Color::cyan()); }
Style border_unfocused() { return fg(Color::dark_gray()); }
Style title_focused() { return fg(Color::cyan()); }
Style title_unfocused() { return fg(Color::dark_gray()); }

Style status_bar() { return surface_style(); }
Style status_ok() { return band_chip(Color::green()); }
Style status_warn() { return band_chip(Color::yellow()); }
Style status_error() { return band_chip(Color::red()); }
Style status_active() { return band_chip(Color::light_blue()); }

Style footer_key() { return band_chip(Color::white()); }
Style footer_label() { return fg(Color::gray()); }

Style thought() { return fg(Color::light_cyan()).italic().dim(); }
Style user_prefix() { return fg_bold(Color::light_cyan()); }
Style assistant_prefix() { return fg_bold(Color::light_yellow()); }
Style steer_prefix() { return fg_bold(Color::light_cyan()); }
Style tool_call() { return fg(Color::magenta()); }
Style tool_result() { return fg(Color::magenta()); }

Style overlay_border() { return fg(Color::light_blue()); }
Style overlay_title() { return fg_bold(Color::light_blue()); }
Style confirm_border() { return fg(Color::yellow()); }

} // namespace marmel::ui::tui::theme

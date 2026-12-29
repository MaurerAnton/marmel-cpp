// SPDX-License-Identifier: AGPL-3.0-only
// Pane geometry solver: root split, M1-M4 body splits, zero-rect rule,
// and narrow/short terminal degradation ladder.
// Rust origin: src/ui/tui/layout.rs.
#pragma once

#include <cstdint>
#include <optional>

#include "marmel/ui/tui/backend.hpp"
#include "marmel/ui/tui/state.hpp"

namespace marmel::ui::tui {

inline constexpr std::uint16_t MIN_COLS = 40;
inline constexpr std::uint16_t MIN_ROWS = 10;

struct HeaderBudget {
    bool show_val = true;
    bool show_ctx = true;
    bool show_elapsed = true;
    bool show_mode = true;
    bool show_task = true;
    bool operator==(const HeaderBudget& o) const = default;
};

HeaderBudget header_budget(std::uint16_t cols) noexcept;
bool compact_legend(std::uint16_t cols) noexcept;
bool workers_detail_present(std::uint16_t cols) noexcept;

struct PaneRects {
    ViewMode mode = ViewMode::Transcript;
    std::optional<Rect> header;
    std::optional<Rect> body;
    std::optional<Rect> status;
    std::optional<Rect> input;
    std::optional<Rect> footer;
    std::optional<Rect> transcript;
    std::optional<Rect> plan;
    std::optional<Rect> workers;
    std::optional<Rect> notice;
    bool operator==(const PaneRects& o) const = default;
};

PaneRects compute_layout(Rect area, const UiView& view);

} // namespace marmel::ui::tui

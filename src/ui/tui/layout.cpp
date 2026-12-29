// SPDX-License-Identifier: AGPL-3.0-only
// Pane geometry solver: root split, M1-M4 body splits, zero-rect rule,
// and narrow/short terminal degradation ladder.
// Rust origin: src/ui/tui/layout.rs.

#include "marmel/ui/tui/layout.hpp"

#include <algorithm>
#include <limits>

namespace marmel::ui::tui {

namespace {

constexpr std::uint16_t BODY_MIN = 6;
constexpr std::uint16_t COLUMN_MIN = 20;
constexpr std::uint16_t NARROW_COLS = 90;
constexpr std::uint16_t COMPACT_COLS = 70;
constexpr std::uint16_t DETAIL_COLS = 60;
constexpr std::uint16_t SHORT_ROWS = 20;

enum class Shape {
    Full,
    Columns,
    Stacked,
};

std::uint16_t input_height(std::uint16_t rows, std::size_t draft_lines) noexcept {
    const std::size_t max_draft = std::numeric_limits<std::uint16_t>::max();
    const std::uint16_t draft =
        static_cast<std::uint16_t>(std::min<std::size_t>(std::max<std::size_t>(draft_lines, 1), max_draft));
    const std::uint16_t wanted =
        (draft > static_cast<std::uint16_t>(std::numeric_limits<std::uint16_t>::max() - 2))
            ? std::numeric_limits<std::uint16_t>::max()
            : static_cast<std::uint16_t>(draft + 2);
    if (rows < SHORT_ROWS) {
        return std::clamp<std::uint16_t>(wanted, 1, 3);
    }
    return std::clamp<std::uint16_t>(wanted, 3, 9);
}

std::optional<FocusPane> side_pane(const UiView& view) noexcept {
    if (view.focus == FocusPane::Plan && view.plan_visible) {
        return FocusPane::Plan;
    }
    if (view.focus == FocusPane::Workers && view.workers_visible) {
        return FocusPane::Workers;
    }
    if (view.plan_visible) {
        return FocusPane::Plan;
    }
    if (view.workers_visible) {
        return FocusPane::Workers;
    }
    return std::nullopt;
}

std::pair<ViewMode, Shape> resolve_body(Rect body, const UiView& view) {
    if (body.width < 2 * COLUMN_MIN || body.height < BODY_MIN) {
        return {ViewMode::Transcript, Shape::Full};
    }
    if (body.width < DETAIL_COLS &&
        (view.mode == ViewMode::Plan || view.mode == ViewMode::Workers)) {
        return {view.mode, Shape::Full};
    }
    if (body.width < NARROW_COLS) {
        switch (view.mode) {
            case ViewMode::Split:
                if (side_pane(view).has_value() && body.height >= 2 * BODY_MIN) {
                    return {ViewMode::Split, Shape::Stacked};
                }
                return {ViewMode::Transcript, Shape::Full};
            case ViewMode::Plan:
            case ViewMode::Workers:
                return {view.mode, Shape::Columns};
            case ViewMode::Transcript:
                return {ViewMode::Transcript, Shape::Full};
        }
    }
    switch (view.mode) {
        case ViewMode::Transcript:
            return {ViewMode::Transcript, Shape::Full};
        case ViewMode::Plan:
        case ViewMode::Workers:
        case ViewMode::Split:
            return {view.mode, Shape::Columns};
    }
    return {ViewMode::Transcript, Shape::Full};
}

} // namespace

HeaderBudget header_budget(std::uint16_t cols) noexcept {
    const bool compact = cols < COMPACT_COLS;
    HeaderBudget b;
    b.show_val = !compact;
    b.show_ctx = !compact;
    b.show_elapsed = !compact;
    b.show_mode = !compact;
    b.show_task = true;
    return b;
}

bool compact_legend(std::uint16_t cols) noexcept {
    return cols < COMPACT_COLS;
}

bool workers_detail_present(std::uint16_t cols) noexcept {
    return cols >= DETAIL_COLS;
}

PaneRects compute_layout(Rect area, const UiView& view) {
    PaneRects rects;
    rects.mode = view.mode;

    if (area.width < MIN_COLS || area.height < MIN_ROWS) {
        rects.mode = ViewMode::Transcript;
        rects.notice = area;
        return rects;
    }

    const std::uint16_t rows = area.height;
    const std::uint16_t status_h = rows < SHORT_ROWS ? 1 : 2;
    const std::uint16_t footer_h = rows < SHORT_ROWS ? 0 : 1;
    const std::uint16_t raw_input_h = input_height(rows, view.input_lines);
    const std::uint16_t chrome = static_cast<std::uint16_t>(1u + status_h + footer_h);
    const std::uint16_t max_input_h =
        rows > static_cast<std::uint16_t>(chrome + 1) ? static_cast<std::uint16_t>(rows - chrome - 1) : 0;
    const std::uint16_t clamped_input_h = std::min(raw_input_h, max_input_h);
    const std::uint16_t body_avail = static_cast<std::uint16_t>(rows - chrome - clamped_input_h);
    const std::uint16_t body_floor = std::min(BODY_MIN, body_avail);

    const auto root = split_vertical(area, {
        Constraint::length(1),
        Constraint::min(body_floor),
        Constraint::length(status_h),
        Constraint::length(clamped_input_h),
        Constraint::length(footer_h),
    });

    const Rect body = root[1];
    rects.header = root[0];
    rects.body = body;
    rects.status = root[2];
    rects.input = root[3];
    if (footer_h > 0) {
        rects.footer = root[4];
    }

    const auto [mode, shape] = resolve_body(body, view);
    rects.mode = mode;

    if (mode == ViewMode::Transcript) {
        rects.transcript = body;
        return rects;
    }
    if (mode == ViewMode::Plan && shape == Shape::Full) {
        rects.plan = body;
        return rects;
    }
    if (mode == ViewMode::Workers && shape == Shape::Full) {
        rects.workers = body;
        return rects;
    }
    if (mode == ViewMode::Plan) {
        const auto cols = split_horizontal(body, {Constraint::percentage(55), Constraint::percentage(45)});
        rects.transcript = cols[0];
        rects.plan = cols[1];
        return rects;
    }
    if (mode == ViewMode::Workers) {
        const auto cols = split_horizontal(body, {Constraint::percentage(55), Constraint::percentage(45)});
        rects.transcript = cols[0];
        rects.workers = cols[1];
        return rects;
    }
    if (shape == Shape::Stacked) {
        const auto stack = split_vertical(body, {Constraint::min(BODY_MIN), Constraint::min(BODY_MIN)});
        const auto side = side_pane(view);
        if (side && *side == FocusPane::Plan) {
            rects.transcript = stack[0];
            rects.plan = stack[1];
        } else if (side && *side == FocusPane::Workers) {
            rects.transcript = stack[0];
            rects.workers = stack[1];
        } else {
            rects.transcript = body;
        }
        return rects;
    }

    // ViewMode::Split with Shape::Columns
    const auto cols = split_horizontal(body, {Constraint::percentage(60), Constraint::percentage(40)});
    const Rect wide = cols[0];
    const Rect side = cols[1];
    rects.transcript = wide;
    if (view.plan_visible && view.workers_visible) {
        if (side.height >= 2 * BODY_MIN) {
            const auto stack = split_vertical(side, {Constraint::min(BODY_MIN), Constraint::min(BODY_MIN)});
            rects.plan = stack[0];
            rects.workers = stack[1];
        } else {
            const auto sp = side_pane(view);
            if (sp && *sp == FocusPane::Workers) {
                rects.workers = side;
            } else {
                rects.plan = side;
            }
        }
    } else if (view.plan_visible) {
        rects.plan = side;
    } else if (view.workers_visible) {
        rects.workers = side;
    } else {
        rects.transcript = body;
    }
    return rects;
}

} // namespace marmel::ui::tui

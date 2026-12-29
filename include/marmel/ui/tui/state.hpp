// SPDX-License-Identifier: AGPL-3.0-only
// Rebuilt TUI view model: ViewMode (M1-M4), FocusPane, OverlayState,
// PlanProgress, ScrollState, UiView, and McpState.
// Rust origin: src/ui/tui/state.rs.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/ui/events.hpp"

namespace marmel::ui::tui {

class TuiRenderer;

enum class FocusedPanel {
    Chat,
    Plan,
    Subagents,
};

enum class ViewMode {
    Transcript, // M1
    Plan,       // M2
    Workers,    // M3
    Split,      // M4
};

enum class FocusPane {
    Input,
    Transcript,
    Plan,
    Workers,
};

std::string_view view_mode_label(ViewMode m) noexcept;
bool view_mode_plan_pane(ViewMode m) noexcept;
bool view_mode_workers_pane(ViewMode m) noexcept;
ViewMode view_mode_for_panes(bool plan_visible, bool workers_visible) noexcept;
bool view_mode_presents(ViewMode m, FocusPane pane) noexcept;
std::string_view view_mode_tag(ViewMode m) noexcept;
std::optional<ViewMode> view_mode_from_tag(std::string_view tag) noexcept;

std::string_view focus_pane_label(FocusPane p) noexcept;
std::array<FocusPane, 4> focus_pane_cycle_order() noexcept;
bool focus_pane_composer_has_focus(FocusPane p) noexcept;
FocusedPanel focus_pane_legacy(FocusPane p) noexcept;
FocusPane focus_pane_from_legacy(FocusedPanel p) noexcept;
std::string_view focus_pane_tag(FocusPane p) noexcept;
std::optional<FocusPane> focus_pane_from_tag(std::string_view tag) noexcept;

enum class OverlayState {
    None,
    Help,
    Confirm,
};

inline constexpr OverlayState overlay_for_surface(bool confirm_open, bool help_open) noexcept {
    if (confirm_open) return OverlayState::Confirm;
    if (help_open) return OverlayState::Help;
    return OverlayState::None;
}

inline constexpr bool overlay_is_open(OverlayState s) noexcept {
    return s != OverlayState::None;
}

struct PlanProgress {
    std::size_t done = 0;
    std::size_t total = 0;
    std::optional<std::string> active_task;

    static PlanProgress from_plan(std::string_view plan_content,
                                  std::optional<std::string_view> active_plan_task,
                                  const std::vector<SubagentDetail>& subagents);

    std::size_t pending() const noexcept { return total > done ? (total - done) : 0; }
    bool has_tasks() const noexcept { return total > 0; }
    std::string progress_label() const;
    bool operator==(const PlanProgress& o) const = default;
};

struct ScrollState {
    std::uint16_t transcript = 0;
    std::uint16_t plan = 0;
    std::uint16_t workers = 0;
    bool operator==(const ScrollState& o) const = default;
};

struct UiView {
    ViewMode mode = ViewMode::Transcript;
    FocusPane focus = FocusPane::Input;
    bool follow = true;
    OverlayState overlay = OverlayState::None;
    bool plan_visible = false;
    bool workers_visible = false;
    bool show_thought = false;
    bool abort_armed = false;
    std::size_t input_lines = 1;
    ScrollState scroll;
    PlanProgress plan;

    static UiView from_renderer(const TuiRenderer& renderer);
    bool focused(FocusPane pane) const noexcept { return focus == pane; }
    bool composer_active() const noexcept { return !overlay_is_open(overlay); }
    bool operator==(const UiView& o) const = default;
};

enum class McpStateKind {
    Starting,
    Settled,
    Failed,
};

struct McpState {
    McpStateKind kind = McpStateKind::Starting;
    std::size_t configured = 0;
    std::size_t up = 0;
    std::string reason;

    bool operator==(const McpState& o) const = default;
};

} // namespace marmel::ui::tui

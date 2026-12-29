// SPDX-License-Identifier: AGPL-3.0-only
// Rebuilt TUI view model: ViewMode (M1-M4), FocusPane, OverlayState,
// PlanProgress, ScrollState, UiView, and McpState.
// Rust origin: src/ui/tui/state.rs.

#include "marmel/ui/tui/state.hpp"

#include <algorithm>

#include "marmel/plan_parse.hpp"
#include "marmel/ui/tui/tui.hpp"

namespace marmel::ui::tui {

std::string_view view_mode_label(ViewMode m) noexcept {
    switch (m) {
        case ViewMode::Transcript: return "M1 Transcript";
        case ViewMode::Plan: return "M2 Plan";
        case ViewMode::Workers: return "M3 Workers";
        case ViewMode::Split: return "M4 Split";
    }
    return "M1 Transcript";
}

bool view_mode_plan_pane(ViewMode m) noexcept {
    return m == ViewMode::Plan || m == ViewMode::Split;
}

bool view_mode_workers_pane(ViewMode m) noexcept {
    return m == ViewMode::Workers || m == ViewMode::Split;
}

ViewMode view_mode_for_panes(bool plan_visible, bool workers_visible) noexcept {
    if (plan_visible && workers_visible) return ViewMode::Split;
    if (plan_visible) return ViewMode::Plan;
    if (workers_visible) return ViewMode::Workers;
    return ViewMode::Transcript;
}

bool view_mode_presents(ViewMode m, FocusPane pane) noexcept {
    switch (pane) {
        case FocusPane::Input:
        case FocusPane::Transcript:
            return true;
        case FocusPane::Plan:
            return view_mode_plan_pane(m);
        case FocusPane::Workers:
            return view_mode_workers_pane(m);
    }
    return false;
}

std::string_view view_mode_tag(ViewMode m) noexcept {
    switch (m) {
        case ViewMode::Transcript: return "transcript";
        case ViewMode::Plan: return "plan";
        case ViewMode::Workers: return "workers";
        case ViewMode::Split: return "split";
    }
    return "transcript";
}

std::optional<ViewMode> view_mode_from_tag(std::string_view tag) noexcept {
    if (tag == "transcript") return ViewMode::Transcript;
    if (tag == "plan") return ViewMode::Plan;
    if (tag == "workers") return ViewMode::Workers;
    if (tag == "split") return ViewMode::Split;
    return std::nullopt;
}

std::string_view focus_pane_label(FocusPane p) noexcept {
    switch (p) {
        case FocusPane::Input: return "Input";
        case FocusPane::Transcript: return "Transcript";
        case FocusPane::Plan: return "Execution Plan";
        case FocusPane::Workers: return "Workers";
    }
    return "Input";
}

std::array<FocusPane, 4> focus_pane_cycle_order() noexcept {
    return {FocusPane::Input, FocusPane::Transcript, FocusPane::Plan, FocusPane::Workers};
}

bool focus_pane_composer_has_focus(FocusPane p) noexcept {
    return p == FocusPane::Input;
}

FocusedPanel focus_pane_legacy(FocusPane p) noexcept {
    switch (p) {
        case FocusPane::Input:
        case FocusPane::Transcript:
            return FocusedPanel::Chat;
        case FocusPane::Plan:
            return FocusedPanel::Plan;
        case FocusPane::Workers:
            return FocusedPanel::Subagents;
    }
    return FocusedPanel::Chat;
}

FocusPane focus_pane_from_legacy(FocusedPanel p) noexcept {
    switch (p) {
        case FocusedPanel::Chat: return FocusPane::Transcript;
        case FocusedPanel::Plan: return FocusPane::Plan;
        case FocusedPanel::Subagents: return FocusPane::Workers;
    }
    return FocusPane::Transcript;
}

std::string_view focus_pane_tag(FocusPane p) noexcept {
    switch (p) {
        case FocusPane::Input: return "input";
        case FocusPane::Transcript: return "chat";
        case FocusPane::Plan: return "plan";
        case FocusPane::Workers: return "subagents";
    }
    return "chat";
}

std::optional<FocusPane> focus_pane_from_tag(std::string_view tag) noexcept {
    if (tag == "input") return FocusPane::Input;
    if (tag == "chat") return FocusPane::Transcript;
    if (tag == "plan") return FocusPane::Plan;
    if (tag == "subagents") return FocusPane::Workers;
    return std::nullopt;
}

PlanProgress PlanProgress::from_plan(std::string_view plan_content,
                                     std::optional<std::string_view> active_plan_task,
                                     const std::vector<SubagentDetail>& subagents) {
    const auto tasks = plan_parse::parse_tasks(plan_content);
    PlanProgress progress;
    progress.total = tasks.size();
    for (const auto& task : tasks) {
        if (task.checkbox == plan_parse::CheckboxState::Checked) {
            ++progress.done;
        }
    }
    if (active_plan_task && !active_plan_task->empty()) {
        progress.active_task = std::string(*active_plan_task);
    } else {
        for (const auto& row : subagents) {
            if (row.is_active) {
                progress.active_task = row.task_id;
                break;
            }
        }
    }
    return progress;
}

std::string PlanProgress::progress_label() const {
    return std::to_string(done) + "/" + std::to_string(total) + " done";
}

UiView UiView::from_renderer(const TuiRenderer& renderer) {
    UiView view;
    view.mode = renderer.view_mode();
    view.focus = renderer.focus();
    view.follow = renderer.follow();
    view.overlay = renderer.overlay();
    view.abort_armed = renderer.is_abort_armed();
    view.plan_visible = renderer.show_plan_panel();
    view.workers_visible = renderer.show_subagent_panel();
    view.show_thought = renderer.show_thought();
    const auto line_count = renderer.composer().lines().size();
    view.input_lines = line_count > 0 ? line_count : 1;
    view.scroll.transcript = renderer.chat_scroll();
    view.scroll.plan = renderer.plan_scroll();
    view.scroll.workers = renderer.subagent_scroll();
    std::optional<std::string_view> active_tid;
    if (const auto& active = renderer.active_plan_task(); active && !active->empty()) {
        active_tid = *active;
    }
    view.plan = PlanProgress::from_plan(renderer.plan_content(), active_tid, renderer.subagents());
    return view;
}

} // namespace marmel::ui::tui

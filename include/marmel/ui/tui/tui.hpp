// SPDX-License-Identifier: AGPL-3.0-only
// Interactive TUI renderer: multi-line undo/redo composer, 4 view modes (M1-M4),
// Help & Confirm overlays, slash commands, worker activity & plan panes, and
// session capture/restore hooks.
// Rust origin: src/ui/tui/{mod,events,render,components/*}.rs.
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/config.hpp"
#include "marmel/orchestrator/delegate.hpp"
#include "marmel/session/session.hpp"
#include "marmel/ui/events.hpp"
#include "marmel/ui/renderer.hpp"
#include "marmel/ui/tui/backend.hpp"
#include "marmel/ui/tui/layout.hpp"
#include "marmel/ui/tui/state.hpp"

namespace marmel::ui::tui {

inline constexpr std::array<std::string_view, 12> ACTIVITY_STATUS_KEYWORDS = {
    "Running", "Delegating", "calling backend", "calling model",
    "Starting", "streaming", "thinking", "Arbitrating",
    "queued", "Queued", "paused", "Paused",
};

inline constexpr std::array<char, 4> SPINNER_FRAMES = {'-', '\\', '|', '/'};

enum class ConfirmAction {
    Abort,
    Exit,
    Reset,
    CancelWorker,
    CancelAll,
};

struct StickyError {
    std::string category;
    std::string detail;
    bool operator==(const StickyError& o) const = default;
};

/// Multi-line text composer with cursor, selection-free editing, and undo/redo history.
class TextComposer {
public:
    TextComposer();

    std::string text() const;
    void set_text(std::string_view text);
    void set_text_and_cursor(std::string_view text, std::size_t byte_offset);
    std::size_t cursor_byte_offset() const;
    std::pair<std::size_t, std::size_t> cursor_row_col() const noexcept { return {row_, col_}; }
    const std::vector<std::string>& lines() const noexcept { return lines_; }
    bool is_empty() const noexcept { return lines_.size() == 1 && lines_[0].empty(); }

    void insert_char(char32_t cp);
    void insert_str(std::string_view s);
    void insert_newline();
    void backspace();
    void del();
    void move_left();
    void move_right();
    void move_up();
    void move_down();
    void move_home();
    void move_end();
    void kill_line_before();
    void kill_line_after();
    void clear();
    bool undo();
    bool redo();

private:
    struct Snapshot {
        std::vector<std::string> lines;
        std::size_t row = 0;
        std::size_t col = 0;
    };
    void push_undo();
    void clamp_cursor();

    std::vector<std::string> lines_;
    std::size_t row_ = 0;
    std::size_t col_ = 0; // byte offset within lines_[row_] on UTF-8 char boundary
    std::vector<Snapshot> undo_stack_;
    std::vector<Snapshot> redo_stack_;
};

class TuiRenderer final : public Renderer {
public:
    explicit TuiRenderer(std::unique_ptr<TerminalBackend> backend = nullptr);
    ~TuiRenderer() override;

    // Renderer interface
    bool init(std::string* err_out = nullptr) override;
    void on_event(const Event& event) override;
    bool flush(std::string* err_out = nullptr) override;
    bool force_flush(std::string* err_out = nullptr) override;
    std::optional<std::string> poll_input() override;
    std::optional<std::string> read_input() override;

    InputState& input_state() override { return input_state_; }
    const InputState& input_state_shared() const override { return input_state_; }
    void request_abort() override;
    void clear_abort() override;
    void request_user_exit() override;
    void shutdown() override;

    void set_subagents(std::vector<SubagentDetail> subagents) override;
    void set_thinking_budgets(const config::Config& cfg) override;
    void reset_active_agent() override;
    void note_steer(const SteerTrace& trace) override;
    bool gates_destructive_commands() const override { return true; }

    session::UiSection capture_ui() const override;
    void restore_panes(const session::UiSection& section) override;
    void announce_restore(const session::RepairReport& report) override;

    // View state transitions
    void set_view_mode(ViewMode mode);
    void set_focus(FocusPane pane);
    void cycle_focus_pane(bool forward = true);
    void set_follow(bool follow);
    void open_help();
    void show_confirm(ConfirmAction action);
    void close_overlay();
    bool is_abort_armed() const;

    // Event handling & frame rendering (directly testable via TestBackend!)
    std::optional<std::string> handle_terminal_event(const TerminalEvent& ev);
    void render_into(Buffer& buf, std::optional<std::pair<std::uint16_t, std::uint16_t>>* cursor_out = nullptr);
    void set_mcp_state(std::optional<McpState> state) override { mcp_state_ = std::move(state); dirty_ = true; }
    void set_plan_content(std::string content);
    void set_orchestrator_context(std::uint64_t tokens, std::size_t max_tokens);

    // Read-only accessors for UiView & unit tests
    ViewMode view_mode() const noexcept { return view_mode_; }
    FocusPane focus() const noexcept { return focus_; }
    bool follow() const noexcept { return follow_; }
    OverlayState overlay() const noexcept { return overlay_; }
    std::optional<ConfirmAction> confirm_action() const noexcept { return confirm_action_; }
    bool show_plan_panel() const noexcept { return show_plan_panel_; }
    bool show_subagent_panel() const noexcept { return show_subagent_panel_; }
    bool show_thought() const noexcept { return show_thought_; }
    const std::vector<std::string>& messages() const noexcept { return messages_; }
    const std::string& status_line() const noexcept { return status_line_; }
    const std::string& plan_content() const noexcept { return plan_content_; }
    const std::optional<std::string>& active_plan_task() const noexcept { return active_plan_task_; }
    const std::vector<SubagentDetail>& subagents() const noexcept { return subagents_; }
    const TextComposer& composer() const noexcept { return composer_; }
    TextComposer& composer_mut() noexcept { return composer_; }
    std::uint16_t chat_scroll() const noexcept { return chat_scroll_; }
    std::uint16_t plan_scroll() const noexcept { return plan_scroll_; }
    std::uint16_t subagent_scroll() const noexcept { return subagent_scroll_; }
    std::size_t selected_subagent_idx() const noexcept { return selected_subagent_idx_; }
    const std::vector<SteerTrace>& steer_traces() const noexcept { return steer_traces_; }
    const std::optional<StickyError>& sticky_error() const noexcept { return sticky_error_; }
    const TerminalBackend* backend() const noexcept { return backend_.get(); }

private:
    std::optional<std::string> handle_key(const KeyEvent& key);
    std::optional<std::string> submit_composer();
    std::optional<std::string> handle_slash_command(std::string_view cmd);
    void poll_plan_file_if_due();
    void refresh_steer_traces();
    void disarm_abort_if_armed();
    bool is_animating() const;
    char current_spinner() const;
    void draw_header(Buffer& buf, Rect area, const UiView& view) const;
    void draw_transcript(Buffer& buf, Rect area, const UiView& view);
    void draw_plan_pane(Buffer& buf, Rect area, const UiView& view);
    void draw_workers_pane(Buffer& buf, Rect area, const UiView& view);
    void draw_status_bar(Buffer& buf, Rect area, const UiView& view) const;
    void draw_input(Buffer& buf, Rect area, const UiView& view,
                    std::optional<std::pair<std::uint16_t, std::uint16_t>>* cursor_out) const;
    void draw_footer(Buffer& buf, Rect area, const UiView& view) const;
    void draw_help_overlay(Buffer& buf, Rect area) const;
    void draw_confirm_overlay(Buffer& buf, Rect area) const;

    std::unique_ptr<TerminalBackend> backend_;
    InputState input_state_;
    bool initialized_ = false;
    bool dirty_ = true;

    // Transcript & streaming state
    std::vector<std::string> messages_;
    std::string current_thought_;
    std::string current_content_;
    std::string status_line_ = "Ready";
    std::string active_agent_ = "Manager";
    std::string steer_sentence_buffer_;
    std::vector<SteerTrace> steer_traces_;
    std::optional<StickyError> sticky_error_;
    std::size_t unread_since_unfollow_ = 0;

    // Subagents
    std::vector<SubagentDetail> subagents_;
    std::map<std::string, std::string> subagent_turn_thinking_;
    std::map<std::string, bool> subagent_is_thinking_;

    // Plan panel
    std::string plan_content_;
    bool had_active_plan_ = false;
    std::optional<std::string> active_plan_task_;
    std::optional<std::chrono::steady_clock::time_point> plan_start_time_;
    std::optional<std::chrono::steady_clock::time_point> plan_completed_time_;
    std::chrono::steady_clock::time_point last_plan_poll_;

    // Composer & command history
    TextComposer composer_;
    std::string input_draft_;
    std::vector<std::string> history_;
    std::optional<std::size_t> history_index_;

    // View & scroll state
    ViewMode view_mode_ = ViewMode::Transcript;
    FocusPane focus_ = FocusPane::Input;
    bool follow_ = true;
    OverlayState overlay_ = OverlayState::None;
    bool help_open_ = false;
    bool confirm_open_ = false;
    std::optional<ConfirmAction> confirm_action_;
    std::optional<std::string> confirm_target_key_;
    std::optional<std::string> pending_confirm_command_;
    bool show_thought_ = false;
    bool show_plan_panel_ = false;
    bool show_subagent_panel_ = false;
    bool plan_auto_scroll_ = true;
    bool subagent_autoscroll_ = true;

    std::uint16_t chat_scroll_ = 0;
    std::uint16_t plan_scroll_ = 0;
    std::uint16_t subagent_scroll_ = 0;
    std::uint16_t subagent_list_scroll_ = 0;
    std::size_t selected_subagent_idx_ = 0;
    std::uint16_t last_chat_max_scroll_ = 0;
    std::uint16_t last_plan_max_scroll_ = 0;
    std::uint16_t last_subagent_max_scroll_ = 0;

    // Budgets, tokens, MCP status, abort arming
    std::map<std::string, std::size_t> thinking_budgets_;
    std::size_t default_thinking_budget_ = 8192;
    std::uint64_t tokens_in_ = 0;
    std::uint64_t tokens_out_ = 0;
    std::uint64_t orchestrator_context_tokens_ = 0;
    std::size_t max_context_tokens_ = 128000;
    std::optional<McpState> mcp_state_;
    std::optional<std::chrono::steady_clock::time_point> abort_armed_at_;
    std::chrono::steady_clock::time_point last_render_at_;
    std::chrono::steady_clock::time_point boot_at_;
    std::vector<std::string> pending_submissions_;
};

void leave_alt_screen();

bool run(const config::Config& cfg,
         std::optional<std::string> initial,
         std::shared_ptr<orchestrator::OrchestratorManager> manager,
         std::string* err_out = nullptr,
         bool* restore_refused_out = nullptr);

} // namespace marmel::ui::tui

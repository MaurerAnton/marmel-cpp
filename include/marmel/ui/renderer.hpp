// SPDX-License-Identifier: AGPL-3.0-only
// Abstract Renderer interface shared by interactive TUI, headless Raw mode, and tests.
// Rust origin: src/ui/mod.rs.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "marmel/config.hpp"
#include "marmel/session/session.hpp"
#include "marmel/ui/events.hpp"
#include "marmel/ui/tui/state.hpp"

namespace marmel::ui {

struct InputState {
    bool aborted = false;
    bool user_exit = false;
};

class Renderer {
public:
    virtual ~Renderer() = default;

    virtual bool init(std::string* err_out = nullptr) = 0;
    virtual void on_event(const Event& event) = 0;
    virtual bool flush(std::string* err_out = nullptr) = 0;
    virtual bool force_flush(std::string* err_out = nullptr) { return flush(err_out); }

    virtual std::optional<std::string> poll_input() { return std::nullopt; }
    virtual std::optional<std::string> read_input() { return std::nullopt; }

    virtual InputState& input_state() = 0;
    virtual const InputState& input_state_shared() const = 0;

    virtual void request_abort() { input_state().aborted = true; }
    virtual bool aborted() const { return input_state_shared().aborted; }
    virtual void clear_abort() {
        auto& st = input_state();
        st.aborted = false;
        st.user_exit = false;
    }
    virtual void request_user_exit() { request_abort(); }
    virtual bool user_exit_requested() const { return input_state_shared().user_exit; }

    virtual void shutdown() = 0;
    virtual void set_subagents(std::vector<SubagentDetail>) {}
    virtual void set_thinking_budgets(const config::Config&) {}
    virtual void set_mcp_state(std::optional<tui::McpState>) {}
    virtual void reset_active_agent() {}
    virtual void note_steer(const SteerTrace&) {}
    virtual bool gates_destructive_commands() const { return false; }

    virtual session::UiSection capture_ui() const { return session::UiSection{}; }
    virtual void restore_panes(const session::UiSection&) {}
    virtual void announce_restore(const session::RepairReport&) {}
};

void restore_terminal_state();

} // namespace marmel::ui

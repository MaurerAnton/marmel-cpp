// SPDX-License-Identifier: AGPL-3.0-only
// Headless pipe-friendly raw renderer streaming labeled lines to stdout.
// Rust origin: src/ui/raw.rs + restore_terminal_state() from src/ui/mod.rs.
#include "marmel/ui/raw.hpp"

#include <iostream>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include <termios.h>
#include <unistd.h>
#endif

#include "marmel/agents/roles.hpp"
#include "marmel/markers.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/session/session.hpp"
#include "marmel/ui/helpers.hpp"
#include "marmel/ui/session.hpp"
#include "marmel/ui/tui/tui.hpp"

namespace marmel::ui::raw {
namespace {

std::string delegation_failed_line(agents::Agent agent,
                                   const std::optional<std::string>& task,
                                   const std::optional<std::string>& reason) {
    std::string t = task.has_value() ? *task : std::string("(no task id)");
    std::string reason_suffix;
    if (reason.has_value() && !reason->empty()) {
        reason_suffix = ": " + *reason;
    }
    return std::string(markers::MARKER_FAILED) + "  " +
           std::string(agents::agent_as_str(agent)) + " on " + t + reason_suffix;
}

std::string_view non_restorable_kind_label(session::NonRestorableKind kind) noexcept {
    switch (kind) {
        case session::NonRestorableKind::CancellationToken: return "CancellationToken";
        case session::NonRestorableKind::JoinHandle: return "JoinHandle";
        case session::NonRestorableKind::PtyProcess: return "PtyProcess";
        case session::NonRestorableKind::DropGuard: return "DropGuard";
        case session::NonRestorableKind::PendingNotice: return "PendingNotice";
        case session::NonRestorableKind::HarnessStats: return "HarnessStats";
        case session::NonRestorableKind::ToolSchemaCharge: return "ToolSchemaCharge";
        case session::NonRestorableKind::WorkerHistory: return "WorkerHistory";
        case session::NonRestorableKind::Other: return "Other";
    }
    return "Other";
}

} // namespace

bool restore() {
#if defined(__unix__) || defined(__APPLE__)
    if (::isatty(STDOUT_FILENO)) {
        // Defensively restore canonical mode and echo in case a prior TUI
        // session left raw mode enabled.
        struct termios t {};
        if (::tcgetattr(STDOUT_FILENO, &t) == 0) {
            if (!(t.c_lflag & ICANON) || !(t.c_lflag & ECHO)) {
                t.c_lflag |= (ICANON | ECHO | ISIG | IEXTEN);
                (void)::tcsetattr(STDOUT_FILENO, TCSANOW, &t);
            }
        }
    }
#endif
    return true;
}

bool run(const config::Config& cfg,
         std::optional<std::string> initial,
         std::shared_ptr<orchestrator::OrchestratorManager> manager,
         std::string* err_out,
         bool* restore_refused_out) {
    RawRenderer renderer;
    auto res = session_runner::run_session(cfg, renderer, std::move(initial), std::move(manager));
    if (restore_refused_out) {
        *restore_refused_out = res.restore_refused.has_value();
    }
    if (!res.ok && err_out) {
        *err_out = res.error;
    }
    return res.ok;
}

RawRenderer::RawRenderer(std::ostream* out) : out_(out) {}

bool RawRenderer::init(std::string* /*err_out*/) {
    return true;
}

void RawRenderer::push_line(std::string_view label, std::string_view text) {
    for (std::string_view chunk : chunk_utf8(text, 512)) {
        buffer_.push_back('[');
        buffer_.append(label);
        buffer_ += "] ";
        buffer_.append(chunk);
        buffer_.push_back('\n');
    }
}

void RawRenderer::on_event(const Event& event) {
    switch (event.kind) {
        case EventKind::Message:
            push_line("assistant", event.text);
            break;
        case EventKind::SteerResponse:
            push_line("steer", event.text);
            break;
        case EventKind::Thinking:
            push_line("thinking", event.text);
            break;
        case EventKind::SubagentMessage:
            push_line(event.agent_tag + ":content", event.text);
            break;
        case EventKind::SubagentThinking:
            push_line(event.agent_tag + ":thinking", event.text);
            break;
        case EventKind::SubagentStreamPause:
            // Stream-arbitration pause transitions stay silent in raw mode.
            break;
        case EventKind::ToolCall:
            push_line("tool", event.text);
            break;
        case EventKind::ToolResult:
            push_line("tool-result", event.text);
            break;
        case EventKind::Status:
            push_line("status", event.text);
            break;
        case EventKind::Delegation:
            if (event.delegation.has_value()) {
                const auto& de = *event.delegation;
                const std::string agent_str(agents::agent_as_str(de.agent));
                const std::string t = de.task.has_value() ? *de.task : std::string("(no task id)");
                switch (de.kind) {
                    case orchestrator::DelegationEventKind::Started:
                        push_line("delegation", "STARTED \xE2\x86\x92 " + agent_str + " on " + t);
                        break;
                    case orchestrator::DelegationEventKind::Queued:
                    case orchestrator::DelegationEventKind::Running:
                        break;
                    case orchestrator::DelegationEventKind::Completed:
                        push_line("delegation", "DONE    " + agent_str + " on " + t);
                        break;
                    case orchestrator::DelegationEventKind::Failed:
                        push_line("delegation",
                                  delegation_failed_line(de.agent, de.task, de.reason));
                        break;
                }
            }
            break;
        case EventKind::Done:
            buffer_ += "[done]\n";
            break;
        case EventKind::TokensIn:
        case EventKind::TokensOut:
            break;
    }
    (void)flush();
}

bool RawRenderer::flush(std::string* err_out) {
    if (buffer_.empty()) {
        return true;
    }
    try {
        if (out_ != nullptr) {
            out_->write(buffer_.data(), static_cast<std::streamsize>(buffer_.size()));
            out_->flush();
        } else {
            std::cout.write(buffer_.data(), static_cast<std::streamsize>(buffer_.size()));
            std::cout.flush();
        }
        buffer_.clear();
        return true;
    } catch (const std::exception& e) {
        if (err_out != nullptr) {
            *err_out = e.what();
        }
        return false;
    }
}

void RawRenderer::request_user_exit() {
    input_state_.aborted = true;
    input_state_.user_exit = true;
    orchestrator::cancel_all();
}

void RawRenderer::shutdown() {
    (void)flush();
}

session::UiSection RawRenderer::capture_ui() const {
    return session::UiSection{};
}

void RawRenderer::restore_panes(const session::UiSection& section) {
    push_line("restore",
              "raw mode has no panes: replaying " + std::to_string(section.chat_messages.size()) +
                  " stored pane line(s); composer/view/subagents/budgets/plan/streaming/"
                  "identity/tokens/abort fields are not representable here");
    for (const auto& line : section.chat_messages) {
        if (line.empty()) {
            buffer_ += "[restored]\n";
            continue;
        }
        push_line("restored", line);
    }
    for (const auto& panel : section.subagent_panels) {
        push_line("restore-skipped",
                  "subagent " + panel.name + " (" + std::to_string(panel.logs.size()) +
                      " log line(s)) has no raw-mode pane");
    }
    if (!section.plan_content.empty()) {
        push_line("restore-skipped",
                  "plan pane (" + std::to_string(section.plan_content.size()) +
                      " byte(s) of plan text, panel visible: " +
                      (section.view.show_plan_panel ? "true" : "false") +
                      ", in-flight task: " +
                      (section.active_plan_task.has_value() ? *section.active_plan_task
                                                            : std::string("none")) +
                      ") has no raw-mode pane");
    }
    if (!section.current_thought.empty() || !section.current_content.empty()) {
        push_line("restore-skipped",
                  "in-flight streaming partials (" + std::to_string(section.current_thought.size()) +
                      " thought byte(s), " + std::to_string(section.current_content.size()) +
                      " content byte(s)) have no raw-mode pane");
    }
    const bool has_active_agent =
        section.active_agent.has_value() && !section.active_agent->empty();
    const bool has_steer_buf =
        section.steer_sentence_buffer.has_value() && !section.steer_sentence_buffer->empty();
    if (has_active_agent || has_steer_buf) {
        push_line("restore-skipped",
                  "agent identity (" +
                      (section.active_agent.has_value() ? *section.active_agent
                                                        : std::string("none")) +
                      " active, steer buffer " +
                      std::to_string(section.steer_sentence_buffer.has_value()
                                         ? section.steer_sentence_buffer->size()
                                         : 0) +
                      " byte(s)) has no raw-mode pane");
    }
    if (section.tokens_in != 0 || section.tokens_out != 0 ||
        section.orchestrator_context_tokens != 0) {
        push_line("restore-skipped",
                  "token witness (in " + std::to_string(section.tokens_in) + ", out " +
                      std::to_string(section.tokens_out) + ", context " +
                      std::to_string(section.orchestrator_context_tokens) +
                      ") is a counter, not a stream line");
    }
    if (section.abort_armed) {
        push_line("restore-skipped",
                  "confirm-abort was armed at capture instant; raw mode has no armed window to "
                  "restore, and re-arming an abort is never automatic");
    }
}

void RawRenderer::announce_restore(const session::RepairReport& report) {
    push_line("restore",
              "session restored: " + std::to_string(report.ui_lines_restored) + " pane line(s), " +
                  std::to_string(report.workers_restored) + " worker(s), " +
                  std::to_string(report.workers_unrecoverable.size()) +
                  " unrecoverable worker(s)");
    for (const auto& notice : report.notices) {
        if (session::is_actionable_restore_notice(notice)) {
            push_line("restore-lost",
                      std::string(non_restorable_kind_label(notice.kind)) + ": " + notice.subject +
                          ": " + notice.detail);
        }
    }
    for (const auto& warning : report.warnings) {
        if (session::is_actionable_restore_warning(warning)) {
            push_line("restore-warning", warning);
        }
    }
    async::log_warn("marmel::ui::raw",
                    "session restore: repair report surfaced to raw mode (ui_lines_restored=" +
                        std::to_string(report.ui_lines_restored) + ", workers_restored=" +
                        std::to_string(report.workers_restored) + ", notices=" +
                        std::to_string(report.notices.size()) + ", warnings=" +
                        std::to_string(report.warnings.size()) + ")");
}

} // namespace marmel::ui::raw

namespace marmel::ui {

void restore_terminal_state() {
    tui::leave_alt_screen();
    (void)raw::restore();
}

} // namespace marmel::ui

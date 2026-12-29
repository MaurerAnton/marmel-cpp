// SPDX-License-Identifier: AGPL-3.0-only
// Interactive session runner driving multi-turn manager & specialist execution,
// session bounds, resume-by-default matrix, atomic bundle commits, and panic flush.
// Rust origin: src/ui/session.rs.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/config.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/manager/loop.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/orchestrator/delegate.hpp"
#include "marmel/session/session.hpp"
#include "marmel/ui/renderer.hpp"
#include "marmel/ui/transcript.hpp"
#include "marmel/ui/tui/state.hpp"

namespace marmel::ui::session_runner {

struct SessionBounds {
    std::chrono::milliseconds turn_idle = std::chrono::seconds(manager::TURN_WATCHDOG_SECS);
    std::chrono::milliseconds turn_hard_cap = std::chrono::seconds(manager::TURN_HARD_CAP_SECS);
    std::uint32_t failure_threshold = manager::TASK_FAILURE_ESCALATION_THRESHOLD;

    static SessionBounds from_config(const config::Config& cfg);
    bool operator==(const SessionBounds& o) const = default;
};

enum class BoundStopKind {
    Deadline,
    TurnCap,
};

struct BoundStopReason {
    BoundStopKind kind = BoundStopKind::TurnCap;
    manager::DeadlineKind deadline_kind = manager::DeadlineKind::Stalled;
    std::string deadline_text;
    std::size_t limit = 0;
    std::size_t turn = 0;

    std::string_view code() const noexcept;
    std::string_view label() const noexcept;
    std::string text() const;
    bool operator==(const BoundStopReason& o) const = default;
};

struct SessionStopReport {
    std::vector<BoundStopReason> stops;

    bool turn_cap_reached() const noexcept;
    std::vector<std::string_view> codes() const;
    bool operator==(const SessionStopReport& o) const = default;
};

manager::ContextEngine build_manager_context(const config::Config& cfg, std::string system_prompt);
std::size_t sync_manager_tool_schema(manager::ContextEngine& ctx, const config::Config& cfg);
std::optional<tui::McpState> mcp_boot_state(std::size_t configured);

// Resume-by-default request state & intent matrix
void set_resume_request(bool resume, bool fresh);
bool explicit_resume_requested(const config::Config& cfg);

enum class ResumeIntentKind {
    Fresh,
    ResumeExplicit,
    ResumeAuto,
};

struct ResumeIntent {
    ResumeIntentKind kind = ResumeIntentKind::Fresh;
    bool should_load() const noexcept { return kind != ResumeIntentKind::Fresh; }
    bool is_explicit() const noexcept { return kind == ResumeIntentKind::ResumeExplicit; }
    bool operator==(const ResumeIntent& o) const = default;
};

ResumeIntent resume_intent(const manager::Plan& plan, const config::Config& cfg);

// Session commit triggers, ledger & throttled pump
enum class CommitTrigger {
    TurnBoundary,
    PreDispatch,
    ToolResult,
    WorkerLifecycle,
    UiEvent,
    Rebirth,
    CleanExit,
    UserAbort,
    PlanArchived,
    Reset,
    Signal,
    Panic,
};

struct SessionCommitLedger {
    std::uint64_t commits_attempted = 0;
    std::uint64_t commits_succeeded = 0;
    std::uint64_t commits_throttled = 0;
    std::uint64_t commits_failed = 0;
    std::optional<std::string> last_error;
};

SessionCommitLedger session_commit_ledger();
void mark_worker_lifecycle_edge();
bool take_worker_lifecycle_edge();

class SessionCommitPump {
public:
    SessionCommitPump(std::filesystem::path bundle,
                      std::string session_id,
                      session::CommitPolicy policy);

    bool maybe_commit(CommitTrigger trigger,
                      const manager::ContextEngine& ctx,
                      const Renderer& renderer,
                      const UiTranscript& transcript,
                      const std::vector<SubagentDetail>& subagents,
                      session::ProcessEnding ending = session::ProcessEnding::in_progress());

    const std::string& session_id() const noexcept { return session_id_; }
    const std::filesystem::path& bundle() const noexcept { return bundle_; }
    bool over_ceiling() const noexcept { return over_ceiling_; }
    void reset_ceiling_latch() noexcept { over_ceiling_ = false; }

private:
    std::filesystem::path bundle_;
    std::string session_id_;
    session::CommitPolicy policy_;
    session::CommitLock lock_;
    std::optional<std::chrono::steady_clock::time_point> last_commit_at_;
    bool throttled_pending_ = false;
    bool over_ceiling_ = false;
};

struct PanicFlushOutcome {
    bool attempted = false;
    bool written = false;
    std::string detail;
};

std::string panic_target_bundle_hint();
PanicFlushOutcome commit_from_panic();

// Plan gate & marker-gated check-off
enum class PlanGateKind {
    NoPlan,
    Active,
    Complete,
    Error,
};

struct PlanGate {
    PlanGateKind kind = PlanGateKind::NoPlan;
    std::vector<std::string> pending_tasks;
    std::string error;
};

PlanGate read_plan_gate(const manager::Plan& plan);

enum class CheckOffOutcomeKind {
    CheckedOff,
    SkippedNotComplete,
    NoTaskId,
    Error,
};

struct CheckOffOutcome {
    CheckOffOutcomeKind kind = CheckOffOutcomeKind::NoTaskId;
    std::string detail;
};

CheckOffOutcome marker_gated_check_off(const manager::Plan& plan,
                                       const std::optional<markers::MissionMarker>& explicit_marker,
                                       std::string_view deliverable_body,
                                       std::optional<std::string_view> task_id);

std::optional<std::string> check_off_warning(std::optional<std::string_view> task_id,
                                             const CheckOffOutcome& outcome);

// Session boot & main loop entrypoints
struct BootReport {
    bool resumed = false;
    bool refused = false;
    std::optional<session::RestoreRefusedError> refusal;
    std::optional<session::RepairReport> repair_report;
    std::string session_id;
};

BootReport boot_if_requested(const config::Config& cfg,
                             const manager::Plan& plan,
                             manager::ContextEngine& ctx,
                             Renderer& renderer,
                             UiTranscript& transcript,
                             std::vector<SubagentDetail>& subagents);

struct RunSessionResult {
    bool ok = true;
    std::string error;
    std::optional<session::RestoreRefusedError> restore_refused;
    SessionStopReport report;
};

RunSessionResult run_session_with_bounds_report(
    const config::Config& cfg,
    Renderer& renderer,
    std::optional<std::string> initial,
    std::shared_ptr<orchestrator::OrchestratorManager> manager,
    SessionBounds bounds);

RunSessionResult run_session_with_bounds(
    const config::Config& cfg,
    Renderer& renderer,
    std::optional<std::string> initial,
    std::shared_ptr<orchestrator::OrchestratorManager> manager,
    SessionBounds bounds);

RunSessionResult run_session(
    const config::Config& cfg,
    Renderer& renderer,
    std::optional<std::string> initial,
    std::shared_ptr<orchestrator::OrchestratorManager> manager);

} // namespace marmel::ui::session_runner

namespace marmel::ui {
using session_runner::run_session;
} // namespace marmel::ui

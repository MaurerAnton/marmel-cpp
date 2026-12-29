// SPDX-License-Identifier: AGPL-3.0-only
// Interactive session runner driving multi-turn manager & specialist execution,
// session bounds, resume-by-default matrix, atomic bundle commits, and panic flush.
// Rust origin: src/ui/session.rs.

#include "marmel/ui/session.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"
#include "marmel/debug_log.hpp"
#include "marmel/harness/common.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/harness/monitor.hpp"
#include "marmel/llm/client.hpp"
#include "marmel/llm/stream.hpp"
#include "marmel/markers.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/pool.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/plan_parse.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"
#include "marmel/types.hpp"
#include "marmel/ui/bridge.hpp"
#include "marmel/ui/helpers.hpp"

namespace marmel::ui::session_runner {

namespace {

std::atomic<bool> g_resume_requested{false};
std::atomic<bool> g_fresh_requested{false};
std::atomic<bool> g_worker_lifecycle_edge{false};

std::mutex g_ledger_mu;
SessionCommitLedger g_commit_ledger;

struct PanicTarget {
    std::filesystem::path bundle;
    std::string session_id;
    session::CommitPolicy policy;
    std::shared_ptr<session::CommitLock> lock;
};

std::mutex g_panic_target_mu;
std::optional<PanicTarget> g_panic_target;

std::string generate_session_uuid() {
    static std::mutex rng_mu;
    static std::mt19937_64 rng([] {
        std::random_device rd;
        std::seed_seq seq{rd(), rd(), rd(), rd()};
        return std::mt19937_64(seq);
    }());
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    {
        std::lock_guard<std::mutex> lk(rng_mu);
        a = rng();
        b = rng();
    }
    // Set UUIDv4 version and variant bits.
    a = (a & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
    b = (b & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
    static constexpr char HEX[] = "0123456789abcdef";
    auto hex_append = [&](std::string& out, std::uint64_t v, int nibbles) {
        for (int i = nibbles - 1; i >= 0; --i) {
            out.push_back(HEX[(v >> (i * 4)) & 0xFU]);
        }
    };
    std::string uuid;
    uuid.reserve(36);
    hex_append(uuid, a >> 32, 8);
    uuid.push_back('-');
    hex_append(uuid, (a >> 16) & 0xFFFFULL, 4);
    uuid.push_back('-');
    hex_append(uuid, a & 0xFFFFULL, 4);
    uuid.push_back('-');
    hex_append(uuid, b >> 48, 4);
    uuid.push_back('-');
    hex_append(uuid, b & 0xFFFFFFFFFFFFULL, 12);
    return uuid;
}

bool trigger_is_throttled(CommitTrigger t) noexcept {
    return t == CommitTrigger::WorkerLifecycle || t == CommitTrigger::UiEvent;
}

session::ProcessEnding ending_for_trigger(CommitTrigger t, session::ProcessEnding explicit_ending) {
    if (explicit_ending.kind != session::ProcessEndingKind::InProgress) {
        return explicit_ending;
    }
    switch (t) {
        case CommitTrigger::CleanExit:    return session::ProcessEnding::clean_tail();
        case CommitTrigger::UserAbort:    return session::ProcessEnding::user_abort();
        case CommitTrigger::PlanArchived: return session::ProcessEnding::plan_archived();
        case CommitTrigger::Reset:        return session::ProcessEnding::reset();
        case CommitTrigger::Panic:        return session::ProcessEnding::panic_hook();
        case CommitTrigger::Signal:       return session::ProcessEnding::signal("SIGTERM");
        default:                          return session::ProcessEnding::in_progress();
    }
}

std::vector<session::WorkerSection> harvest_worker_sections() {
    std::vector<session::WorkerSection> out;
    auto entries = orchestrator::list_all_workers();
    out.reserve(entries.size());
    for (const auto& entry : entries) {
        auto journal = session::registry_get(entry.key);
        out.push_back(session::project_worker_section(entry, journal.get()));
    }
    return out;
}

session::IdentityFloors current_identity_floors() {
    return session::IdentityFloors{
        orchestrator::worker_id_floor(),
        orchestrator::completed_seq_floor(),
        orchestrator::notice::notice_id_floor(),
    };
}

session::UiJournalRecord ui_record_to_journal(const UiRecord& rec) {
    session::UiJournalRecord j;
    switch (rec.kind) {
        case UiRecordKind::User:
            j.kind = session::UiJournalRecordKind::User;
            j.text = rec.text;
            break;
        case UiRecordKind::Assistant:
            j.kind = session::UiJournalRecordKind::Assistant;
            j.content = rec.content;
            j.thinking = rec.thinking;
            break;
        case UiRecordKind::SteerResponse:
            j.kind = session::UiJournalRecordKind::SteerResponse;
            j.text = rec.text;
            break;
        case UiRecordKind::ToolCall:
            j.kind = session::UiJournalRecordKind::ToolCall;
            j.display = rec.display;
            break;
        case UiRecordKind::ToolResult:
            j.kind = session::UiJournalRecordKind::ToolResult;
            j.display = rec.display;
            break;
        case UiRecordKind::TaskCompleted:
            j.kind = session::UiJournalRecordKind::TaskCompleted;
            j.task_id = rec.task_id;
            break;
        case UiRecordKind::TaskFailed:
            j.kind = session::UiJournalRecordKind::TaskFailed;
            j.task_id = rec.task_id;
            j.reason = rec.reason;
            break;
        case UiRecordKind::Status:
            j.kind = session::UiJournalRecordKind::Status;
            j.text = rec.text;
            break;
    }
    return j;
}

UiRecord journal_to_ui_record(const session::UiJournalRecord& j) {
    switch (j.kind) {
        case session::UiJournalRecordKind::User:
            return UiRecord::user(j.text);
        case session::UiJournalRecordKind::Assistant:
            return UiRecord::assistant(j.content, j.thinking);
        case session::UiJournalRecordKind::SteerResponse:
            return UiRecord::steer_response(j.text);
        case session::UiJournalRecordKind::ToolCall:
            return UiRecord::tool_call(j.display);
        case session::UiJournalRecordKind::ToolResult:
            return UiRecord::tool_result(j.display);
        case session::UiJournalRecordKind::TaskCompleted:
            return UiRecord::task_completed(j.task_id);
        case session::UiJournalRecordKind::TaskFailed:
            return UiRecord::task_failed(j.task_id, j.reason);
        case session::UiJournalRecordKind::Status:
            return UiRecord::status(j.text);
    }
    return UiRecord::status(j.text);
}

SubagentDetail subagent_detail_from_panel(const session::SubagentPanel& panel) {
    SubagentDetail d;
    d.name = panel.name;
    d.task_id = panel.task_id;
    d.prompt = panel.prompt;
    if (panel.started_at.has_value()) {
        d.started_at = panel.started_at->to_instant();
    }
    if (panel.worked_duration_secs > 0.0) {
        d.worked_duration = std::chrono::milliseconds(
            static_cast<std::int64_t>(panel.worked_duration_secs * 1000.0));
    }
    if (panel.last_activity_at.has_value()) {
        d.last_activity_at = panel.last_activity_at->to_instant();
    }
    d.logs = panel.logs;
    d.thinking = panel.thinking;
    d.content = panel.content;
    d.is_active = panel.is_active;
    d.context_tokens = panel.context_tokens;
    if (panel.queue.has_value()) {
        d.queue = QueueState{panel.queue->position, panel.queue->of};
    }
    d.paused = panel.paused;
    return d;
}

std::vector<SubagentDetail> seed_restored_subagent_rows(
    const std::vector<session::SubagentPanel>& panels,
    const std::vector<std::pair<std::string, std::string>>& interrupted) {
    std::vector<SubagentDetail> rows;
    rows.reserve(panels.size() + interrupted.size());
    for (const auto& panel : panels) {
        rows.push_back(subagent_detail_from_panel(panel));
    }
    for (const auto& [key, _prior] : interrupted) {
        bool exists = std::any_of(rows.begin(), rows.end(),
                                  [&](const SubagentDetail& r) { return r.name == key; });
        if (exists) {
            continue;
        }
        if (auto row = subagent_row_for_registry_key(key); row.has_value()) {
            rows.push_back(std::move(*row));
        }
    }
    return rows;
}

void surface_plan_warning(Renderer& renderer, UiTranscript& transcript, std::string warning) {
    async::log_warn("session", warning);
    renderer.on_event(Event::status(warning));
    transcript.append(UiRecord::status(std::move(warning)));
}

void surface_compaction_outcome(Renderer& renderer,
                                UiTranscript& transcript,
                                const manager::CompactionOutcome& outcome,
                                std::size_t max_context_tokens) {
    if (outcome.kind == manager::CompactionOutcomeKind::NotNeeded) {
        return;
    }
    if (outcome.kind == manager::CompactionOutcomeKind::Compacted) {
        renderer.on_event(Event::status("context compacted"));
        return;
    }
    const std::size_t target = manager::compaction_target(max_context_tokens);
    const std::size_t reclaimed =
        outcome.before_tokens > outcome.after_tokens ? (outcome.before_tokens - outcome.after_tokens) : 0;
    std::string warning =
        "(SYSTEM WARNING: automatic context compaction could not reach its target — removed " +
        std::to_string(outcome.removed_messages) + " messages / " + std::to_string(reclaimed) +
        " tokens and the transcript is still " + std::to_string(outcome.after_tokens) +
        " tokens against a " + std::to_string(target) +
        "-token target, i.e. above the compaction threshold. The pinned prefix alone exceeds the "
        "target; a rebirth or a shorter goal is required, the transcript is being sent over budget.)";
    async::log_warn("session", warning);
    renderer.on_event(Event::status(warning));
    transcript.append(UiRecord::status(std::move(warning)));
}

bool ensure_pairing_at_boundary(std::string_view site,
                                manager::ContextEngine& ctx,
                                Renderer& renderer,
                                UiTranscript& transcript) {
    auto before = ctx.messages();
    auto repaired = manager::repair_tool_call_pairs(before);
    if (repaired.size() == before.size()) {
        bool same = true;
        for (std::size_t i = 0; i < before.size(); ++i) {
            if (before[i].role != repaired[i].role ||
                before[i].tool_call_id != repaired[i].tool_call_id ||
                before[i].content != repaired[i].content) {
                same = false;
                break;
            }
        }
        if (same) {
            return false;
        }
    }
    ctx.messages_mut() = std::move(repaired);
    session::capture_into_session_state(ctx);
    std::string note = "tool-call pairing repaired (" + std::string(site) +
                       "): missing tool results synthesized as `" +
                       std::string(manager::ABORTED_TOOL_RESULT) + "`";
    async::log_warn("session", note);
    renderer.on_event(Event::status(note));
    transcript.append(UiRecord::status(std::move(note)));
    return true;
}

std::string failure_key_for(std::string_view name,
                            const Json& args,
                            std::optional<std::string_view> task_id,
                            const manager::Plan& plan) {
    if (task_id.has_value()) {
        std::string cleaned = clean_task_id_string(*task_id);
        if (!cleaned.empty()) {
            return "task:" + cleaned;
        }
    }
    if (name == tool_names::TOOL_ARCHIVE_PLAN) {
        std::string state = plan.is_complete()
                                ? "complete"
                                : ("pending" + std::to_string(plan.pending_tasks().size()));
        return "tool:" + std::string(tool_names::TOOL_ARCHIVE_PLAN) + ":" + state;
    }
    std::string sig = text_util::truncate_with_ellipsis(args.dump(), 120);
    return "tool:" + std::string(name) + ":" + sig;
}

std::string failure_label(std::string_view key) {
    auto colon = key.find(':');
    if (colon == std::string_view::npos) {
        return std::string(key);
    }
    std::string_view kind = key.substr(0, colon);
    std::string_view rest = key.substr(colon + 1);
    if (kind == "task") {
        return "task " + std::string(rest);
    }
    if (kind == "tool") {
        auto next_colon = rest.find(':');
        return std::string(next_colon == std::string_view::npos ? rest : rest.substr(0, next_colon));
    }
    return std::string(key);
}

std::string failure_escalation_note(std::string_view key, std::uint32_t count) {
    return "(SYSTEM NOTICE: " + failure_label(key) + " has failed " + std::to_string(count) +
           " times in this session. Do NOT retry it unchanged: narrow the task, gather the "
           "missing context, split it into smaller tasks, or report it as a blocker and replan. "
           "Blindly repeating the same call is itself a failure.)";
}

std::string failure_refusal_message(std::string_view key, std::uint32_t count) {
    return "ERROR: failure budget exhausted - " + failure_label(key) + " has failed " +
           std::to_string(count) +
           " times this session, so the session refuses to run it unchanged. Change strategy "
           "(different arguments, smaller scope, missing context gathered) or report the blocker "
           "to the user.";
}

void project_subagent_pane(std::vector<SubagentDetail>& subagents, Renderer& renderer) {
    if (project_subagent_rows(subagents)) {
        renderer.set_subagents(subagents);
    }
}

void project_then_drain_delegation(Renderer& renderer,
                                   std::vector<SubagentDetail>& subagents,
                                   UiTranscript* transcript) {
    project_subagent_pane(subagents, renderer);
    drain_delegation_events_with_transcript(renderer, subagents, transcript);
}

void forward_ui_event(std::vector<SubagentDetail>& subagents,
                      Renderer& renderer,
                      const Event& ev) {
    if (ev.kind == EventKind::SubagentStreamPause) {
        update_subagent_paused(subagents, ev.agent_tag, ev.paused);
        renderer.set_subagents(subagents);
    }
    renderer.on_event(ev);
}

std::string join_strings(const std::vector<std::string>& items, std::string_view sep) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) {
            out.append(sep);
        }
        out.append(items[i]);
    }
    return out;
}

} // namespace

SessionBounds SessionBounds::from_config(const config::Config& cfg) {
    SessionBounds b;
    b.turn_idle = std::chrono::seconds(manager::TURN_WATCHDOG_SECS);
    b.turn_hard_cap =
        std::chrono::seconds(config::effective_manager_turn_hard_cap_secs(cfg.manager_turn_hard_cap_secs));
    b.failure_threshold = manager::TASK_FAILURE_ESCALATION_THRESHOLD;
    return b;
}

std::string_view BoundStopReason::code() const noexcept {
    if (kind == BoundStopKind::TurnCap) {
        return "turn_cap";
    }
    return deadline_kind == manager::DeadlineKind::HardCap ? "turn_hard_cap" : "turn_watchdog";
}

std::string_view BoundStopReason::label() const noexcept {
    if (kind == BoundStopKind::TurnCap) {
        return "turn budget";
    }
    if (deadline_kind == manager::DeadlineKind::HardCap ||
        deadline_text.find("hard cap") != std::string::npos) {
        return "turn hard cap";
    }
    return "turn watchdog";
}

std::string BoundStopReason::text() const {
    if (kind == BoundStopKind::Deadline) {
        return deadline_text;
    }
    return std::string(code()) + ": turn budget exhausted — the per-request limit is " +
           std::to_string(limit) + " turns and all " + std::to_string(limit) +
           " ran, so turn " + std::to_string(turn) +
           " was refused. This request stopped at the turn budget, not because the work finished; "
           "split the goal or send a new instruction to continue.";
}

bool SessionStopReport::turn_cap_reached() const noexcept {
    return std::any_of(stops.begin(), stops.end(),
                       [](const BoundStopReason& r) { return r.kind == BoundStopKind::TurnCap; });
}

std::vector<std::string_view> SessionStopReport::codes() const {
    std::vector<std::string_view> out;
    out.reserve(stops.size());
    for (const auto& s : stops) {
        out.push_back(s.code());
    }
    return out;
}

manager::ContextEngine build_manager_context(const config::Config& cfg, std::string system_prompt) {
    manager::ContextEngine ctx(cfg.max_context_tokens);
    ctx.set_system_prompt(std::move(system_prompt));
    (void)sync_manager_tool_schema(ctx, cfg);
    return ctx;
}

std::size_t sync_manager_tool_schema(manager::ContextEngine& ctx, const config::Config& cfg) {
    const std::size_t previous = ctx.tool_schema_tokens();
    auto advertised = manager::manager_wire_tools(cfg.effective_orchestration_mcp_servers());
    const std::size_t count = advertised.size();
    ctx.set_tools(std::move(advertised));
    const std::size_t charged = ctx.tool_schema_tokens();
    if (previous != charged) {
        async::log_info("session",
                        std::string("tool-schema budget ") +
                            (previous == 0 ? "charged" : "re-priced") + ": " +
                            std::to_string(previous) + " -> " + std::to_string(charged) +
                            " tokens across " + std::to_string(count) + " advertised tool(s)");
    }
    return charged;
}

std::optional<tui::McpState> mcp_boot_state(std::size_t configured) {
    if (configured == 0) {
        return std::nullopt;
    }
    auto gate = harness::current_mcp_gate();
    if (!gate || !gate->manager()) {
        return std::nullopt;
    }
    const auto st = gate->manager()->boot_status();
    if (!st.complete) {
        return tui::McpState{tui::McpStateKind::Starting, configured, st.servers_ready, {}};
    }
    if (st.servers_ready >= configured) {
        return std::nullopt;
    }
    if (st.servers_failed > 0 && st.servers_ready == 0) {
        return tui::McpState{
            tui::McpStateKind::Failed,
            configured,
            0,
            st.errors.empty() ? "MCP boot failed" : join_strings(st.errors, "; "),
        };
    }
    return tui::McpState{tui::McpStateKind::Settled, configured, st.servers_ready, {}};
}

void set_resume_request(bool resume, bool fresh) {
    g_resume_requested.store(resume, std::memory_order_seq_cst);
    g_fresh_requested.store(fresh, std::memory_order_seq_cst);
}

bool explicit_resume_requested(const config::Config& cfg) {
    return (g_resume_requested.load(std::memory_order_seq_cst) || cfg.session_resume) &&
           !g_fresh_requested.load(std::memory_order_seq_cst);
}

ResumeIntent resume_intent(const manager::Plan& plan, const config::Config& cfg) {
    if (g_fresh_requested.load(std::memory_order_seq_cst)) {
        return ResumeIntent{ResumeIntentKind::Fresh};
    }
    if (explicit_resume_requested(cfg)) {
        return ResumeIntent{ResumeIntentKind::ResumeExplicit};
    }
    if (!cfg.session_enabled) {
        return ResumeIntent{ResumeIntentKind::Fresh};
    }
    const auto st = plan.work_state();
    if (st.kind == manager::PlanWorkStateKind::Unfinished) {
        async::log_info("session",
                        "resume-by-default: the execution plan at " + plan.plan_path().string() +
                            " still has " + std::to_string(st.pending_tasks.size()) +
                            " unchecked task(s), so this run continues the previous one");
        return ResumeIntent{ResumeIntentKind::ResumeAuto};
    }
    if (st.kind == manager::PlanWorkStateKind::Unknown) {
        async::log_warn("session",
                        "resume-by-default: " + st.error +
                            " — starting fresh instead of resuming on a guess");
    }
    return ResumeIntent{ResumeIntentKind::Fresh};
}

SessionCommitLedger session_commit_ledger() {
    std::lock_guard<std::mutex> lk(g_ledger_mu);
    return g_commit_ledger;
}

void mark_worker_lifecycle_edge() {
    g_worker_lifecycle_edge.store(true, std::memory_order_seq_cst);
}

bool take_worker_lifecycle_edge() {
    return g_worker_lifecycle_edge.exchange(false, std::memory_order_seq_cst);
}

SessionCommitPump::SessionCommitPump(std::filesystem::path bundle,
                                     std::string session_id,
                                     session::CommitPolicy policy)
    : bundle_(std::move(bundle)),
      session_id_(session_id.empty() ? generate_session_uuid() : std::move(session_id)),
      policy_(policy) {
    std::lock_guard<std::mutex> lk(g_panic_target_mu);
    g_panic_target = PanicTarget{
        bundle_,
        session_id_,
        policy_,
        std::make_shared<session::CommitLock>(),
    };
}

bool SessionCommitPump::maybe_commit(CommitTrigger trigger,
                                     const manager::ContextEngine& ctx,
                                     const Renderer& renderer,
                                     const UiTranscript& transcript,
                                     const std::vector<SubagentDetail>& /*subagents*/,
                                     session::ProcessEnding ending) {
    {
        std::lock_guard<std::mutex> lk(g_ledger_mu);
        ++g_commit_ledger.commits_attempted;
    }

    if (over_ceiling_ && trigger != CommitTrigger::Reset && trigger != CommitTrigger::Rebirth &&
        trigger != CommitTrigger::CleanExit && trigger != CommitTrigger::UserAbort &&
        trigger != CommitTrigger::PlanArchived) {
        std::lock_guard<std::mutex> lk(g_ledger_mu);
        ++g_commit_ledger.commits_throttled;
        return false;
    }

    if (trigger == CommitTrigger::ToolResult && !policy_.allow_throttled) {
        std::lock_guard<std::mutex> lk(g_ledger_mu);
        ++g_commit_ledger.commits_throttled;
        return false;
    }

    if (trigger_is_throttled(trigger)) {
        if (last_commit_at_.has_value()) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - *last_commit_at_);
            if (elapsed < policy_.min_interval) {
                throttled_pending_ = true;
                std::lock_guard<std::mutex> lk(g_ledger_mu);
                ++g_commit_ledger.commits_throttled;
                return false;
            }
        }
    } else {
        throttled_pending_ = false;
    }

    session::capture_into_session_state(ctx);

    session::CapturePayload payload;
    payload.manager = session::capture_manager_section(ctx);
    session::UiSection ui = renderer.capture_ui();
    if (ui.journal.empty() && !transcript.records().empty()) {
        ui.journal.reserve(transcript.records().size());
        for (const auto& rec : transcript.records()) {
            ui.journal.push_back(ui_record_to_journal(rec));
        }
    }
    payload.ui = std::move(ui);
    payload.workers = harvest_worker_sections();
    payload.identity_floors = current_identity_floors();

    const session::ProcessEnding resolved_ending = ending_for_trigger(trigger, ending);
    auto wr = session::write_bundle(bundle_, session_id_, payload, resolved_ending, policy_, lock_);
    if (wr.is_ok()) {
        last_commit_at_ = std::chrono::steady_clock::now();
        throttled_pending_ = false;
        over_ceiling_ = false;
        std::lock_guard<std::mutex> lk(g_ledger_mu);
        ++g_commit_ledger.commits_succeeded;
        return true;
    }

    std::string err_msg = wr.error.has_value() ? wr.error->message() : "unknown commit error";
    if (err_msg.find("size ceiling") != std::string::npos ||
        err_msg.find("max_bundle_bytes") != std::string::npos) {
        over_ceiling_ = true;
    }
    {
        std::lock_guard<std::mutex> lk(g_ledger_mu);
        ++g_commit_ledger.commits_failed;
        g_commit_ledger.last_error = err_msg;
    }
    async::log_warn("session", "session commit failed: " + err_msg);
    return false;
}

std::string panic_target_bundle_hint() {
    std::lock_guard<std::mutex> lk(g_panic_target_mu);
    if (g_panic_target.has_value()) {
        return g_panic_target->bundle.string();
    }
    return "no session bundle";
}

PanicFlushOutcome commit_from_panic() {
    std::optional<PanicTarget> target;
    {
        std::lock_guard<std::mutex> lk(g_panic_target_mu);
        target = g_panic_target;
    }
    if (!target.has_value()) {
        return PanicFlushOutcome{
            false,
            false,
            "no session bundle is registered in this process (panic occurred before session start "
            "or session capture is disabled)",
        };
    }

    auto last = session::last_commit_snapshot();
    if (!last.has_value()) {
        return PanicFlushOutcome{
            true,
            false,
            "no successful commit exists for " + target->bundle.string() +
                " yet; the session died before its first commit",
        };
    }
    if (last->bundle != target->bundle) {
        return PanicFlushOutcome{
            true,
            false,
            "last successful commit belongs to a different bundle; refusing to mark " +
                target->bundle.string(),
        };
    }

    auto wr = session::rewrite_manifest_ending(
        target->bundle, session::ProcessEnding::panic_hook(), *target->lock);
    if (wr.is_ok()) {
        std::lock_guard<std::mutex> lk(g_ledger_mu);
        ++g_commit_ledger.commits_attempted;
        ++g_commit_ledger.commits_succeeded;
        return PanicFlushOutcome{
            true,
            true,
            "the session bundle " + target->bundle.string() +
                " was marked panicHook (session id " + target->session_id +
                "): a later --resume will see an interrupted session",
        };
    }

    std::string detail = wr.error.has_value() ? wr.error->message() : "manifest rewrite failed";
    {
        std::lock_guard<std::mutex> lk(g_ledger_mu);
        ++g_commit_ledger.commits_attempted;
        ++g_commit_ledger.commits_failed;
        g_commit_ledger.last_error = detail;
    }
    return PanicFlushOutcome{
        true,
        false,
        "the panic-hook flush of " + target->bundle.string() + " failed: " + detail,
    };
}

PlanGate read_plan_gate(const manager::Plan& plan) {
    std::string io_err;
    auto content_opt = plan.read(&io_err);
    if (!io_err.empty()) {
        return PlanGate{
            PlanGateKind::Error,
            {},
            "execution plan at " + plan.plan_path().string() + " could not be read: " + io_err +
                " — plan state is UNKNOWN, NOT 'all tasks done'",
        };
    }
    if (!content_opt.has_value() || text_util::trim(*content_opt).empty()) {
        return PlanGate{PlanGateKind::NoPlan, {}, {}};
    }
    const std::string& content = *content_opt;
    if (plan_parse::all_task_ids(content).empty()) {
        return PlanGate{
            PlanGateKind::Error,
            {},
            "execution plan at " + plan.plan_path().string() +
                " could not be parsed: it holds text but no `- [ ] [t-xxx]` task lines — "
                "plan state is UNKNOWN, NOT 'all tasks done'",
        };
    }
    auto pending = plan_parse::unchecked_task_ids(content);
    if (!pending.empty()) {
        return PlanGate{PlanGateKind::Active, std::move(pending), {}};
    }
    if (plan_parse::has_checked_box(content)) {
        return PlanGate{PlanGateKind::Complete, {}, {}};
    }
    return PlanGate{PlanGateKind::NoPlan, {}, {}};
}

CheckOffOutcome marker_gated_check_off(const manager::Plan& plan,
                                       const std::optional<markers::MissionMarker>& explicit_marker,
                                       std::string_view deliverable_body,
                                       std::optional<std::string_view> task_id) {
    if (!task_id.has_value()) {
        return CheckOffOutcome{CheckOffOutcomeKind::NoTaskId, {}};
    }
    std::string bound = task_id::normalize_task_id(*task_id).value_or(std::string(*task_id));
    if (bound.empty()) {
        return CheckOffOutcome{CheckOffOutcomeKind::NoTaskId, {}};
    }

    std::string io_err;
    auto content_opt = plan.read(&io_err);
    if (!io_err.empty()) {
        return CheckOffOutcome{CheckOffOutcomeKind::Error, io_err};
    }
    const std::string content = content_opt.value_or("");
    const bool already_checked = plan_parse::is_checked_task(content, bound);
    const bool still_pending = plan_parse::is_pending_task(content, bound);
    if (already_checked && !still_pending) {
        return CheckOffOutcome{CheckOffOutcomeKind::CheckedOff, "already checked"};
    }

    if (plan.check_plan_on_deliverable(explicit_marker, deliverable_body, bound)) {
        return CheckOffOutcome{CheckOffOutcomeKind::CheckedOff, "checked off"};
    }

    if (plan_parse::is_checked_task(content, bound)) {
        return CheckOffOutcome{CheckOffOutcomeKind::CheckedOff, "already checked"};
    }
    if (!text_util::trim(content).empty() && plan_parse::all_task_ids(content).empty()) {
        return CheckOffOutcome{
            CheckOffOutcomeKind::Error,
            "the execution plan at " + plan.plan_path().string() +
                " holds no parseable `- [ ] [t-id]` task line",
        };
    }
    if (!plan_parse::find_task_line(content, bound).has_value()) {
        return CheckOffOutcome{CheckOffOutcomeKind::NoTaskId, "task not in plan"};
    }

    auto resolved = markers::MissionMarker::resolve(explicit_marker, deliverable_body);
    if (!resolved.has_value()) {
        return CheckOffOutcome{
            CheckOffOutcomeKind::SkippedNotComplete,
            "deliverable carries no " + std::string(markers::MARKER_COMPLETE) + " marker",
        };
    }
    if (resolved->kind == markers::MissionMarkerKind::Complete) {
        if (resolved->task_id.has_value() && !plan_parse::task_id_eq(bound, *resolved->task_id)) {
            return CheckOffOutcome{
                CheckOffOutcomeKind::SkippedNotComplete,
                "completion marker names [" + *resolved->task_id + "] instead of [" + bound + "]",
            };
        }
        return CheckOffOutcome{
            CheckOffOutcomeKind::SkippedNotComplete,
            "check-off declined by fail-closed owner policy",
        };
    }
    std::string_view verdict = (resolved->kind == markers::MissionMarkerKind::Replan)
                                   ? markers::MARKER_REPLAN
                                   : markers::MARKER_FAILED;
    return CheckOffOutcome{
        CheckOffOutcomeKind::SkippedNotComplete,
        "deliverable returned a " + std::string(verdict) + " verdict",
    };
}

std::optional<std::string> check_off_warning(std::optional<std::string_view> task_id,
                                             const CheckOffOutcome& outcome) {
    const std::string tid = task_id.has_value() ? std::string(*task_id) : "unbound";
    switch (outcome.kind) {
        case CheckOffOutcomeKind::CheckedOff:
        case CheckOffOutcomeKind::NoTaskId:
            return std::nullopt;
        case CheckOffOutcomeKind::SkippedNotComplete:
            return "task " + tid + " returned without completion (" + outcome.detail +
                   ") — the plan box stays unchecked";
        case CheckOffOutcomeKind::Error:
            return "plan check-off for [" + tid + "] failed: " + outcome.detail +
                   " — plan state is UNKNOWN, the box was NOT checked";
    }
    return std::nullopt;
}

BootReport boot_if_requested(const config::Config& cfg,
                             const manager::Plan& plan,
                             manager::ContextEngine& ctx,
                             Renderer& renderer,
                             UiTranscript& transcript,
                             std::vector<SubagentDetail>& subagents) {
    BootReport report;
    report.session_id = generate_session_uuid();

    const ResumeIntent intent = resume_intent(plan, cfg);
    if (!intent.should_load()) {
        return report;
    }

    const auto bundle = session::bundle_dir(plan);
    auto outcome = session::load_bundle(bundle);

    if (outcome.kind == session::RestoreOutcomeKind::NoBundle) {
        std::vector<std::string> lines;
        lines.push_back("No session bundle at " + bundle.string() + ": starting fresh.");
        if (!outcome.orphan_members.empty()) {
            lines.push_back(std::to_string(outcome.orphan_members.size()) +
                            " member-looking file(s) sit under " + bundle.string() +
                            " without manifest.json: " + join_strings(outcome.orphan_members, ", "));
        }
        for (const auto& leg : outcome.legacy_journals) {
            lines.push_back("Legacy journal " + leg.string() +
                            " was found and is NOT restorable: session bundle is the only durable format.");
        }
        for (const auto& line : lines) {
            async::log_warn("session", line);
            if (intent.is_explicit()) {
                renderer.on_event(Event::status(line));
                transcript.append(UiRecord::status(line));
            }
        }
        return report;
    }

    if (outcome.kind == session::RestoreOutcomeKind::Refused) {
        session::Refusal ref = outcome.refusal.value_or(
            session::Refusal::make(session::RefusalCode::Io, "session bundle refused"));
        if (!intent.is_explicit()) {
            async::log_warn("session",
                            "implicit resume refused (" +
                                std::string(session::refusal_code_label(ref.code)) +
                                "): continuing with a fresh session — " + ref.display(bundle));
            return report;
        }
        std::vector<std::string> lines = {
            ref.display(bundle),
            "Session restore refused (" + std::string(session::refusal_code_label(ref.code)) +
                "): nothing was installed, and no fresh session is started under --resume — "
                "this run stops with exit code " +
                std::to_string(session::EXIT_RESTORE_REFUSED) + ".",
        };
        for (const auto& line : lines) {
            async::log_warn("session", line);
            renderer.on_event(Event::status(line));
            transcript.append(UiRecord::status(line));
        }
        report.refused = true;
        report.refusal = session::RestoreRefusedError{std::move(ref), bundle};
        return report;
    }

    // Restored or PartiallyRestored: install workers + floors, manager messages, UI panes, N-MGR-1.
    auto& sess = *outcome.session;
    auto& repair = outcome.report;

    auto wrep = session::install_restored_workers(sess.workers, sess.identity_floors);
    repair.workers_restored = wrep.interrupted.size() + wrep.completed_restored.size();
    repair.completed_dropped_by_ring_cap = wrep.completed_dropped_by_ring_cap;
    for (const auto& n : wrep.notices) {
        repair.notices.push_back(n);
    }
    for (const auto& w : wrep.warnings) {
        repair.warnings.push_back(w);
    }

    repair.notices.push_back(session::NonRestorableNotice{
        session::NonRestorableKind::ToolSchemaCharge,
        "session",
        "tool-schema token charge re-priced to " + std::to_string(ctx.tool_schema_tokens()) +
            " token(s) for this process",
    });
    repair.notices.push_back(session::NonRestorableNotice{
        session::NonRestorableKind::HarnessStats,
        "session",
        "harness intervention counters restarted from zero",
    });

    session::install_restored_messages(ctx, sess.manager.messages);
    ctx.set_advisory_emitted(sess.manager.rebirth_advisory_emitted);
    ctx.set_consecutive_rebirths(sess.manager.consecutive_rebirths);

    renderer.restore_panes(sess.ui);
    subagents = seed_restored_subagent_rows(sess.ui.subagent_panels, wrep.interrupted);
    renderer.set_subagents(subagents);
    renderer.announce_restore(repair);

    for (const auto& rec : sess.ui.journal) {
        transcript.append(journal_to_ui_record(rec));
    }

    std::string summary = "Session restored (session id " + sess.session_id + "): " +
                          std::to_string(sess.manager.messages.size()) + " manager message(s), " +
                          std::to_string(repair.workers_restored) + " worker(s), " +
                          std::to_string(sess.ui.chat_messages.size()) + " pane line(s).";
    transcript.append(UiRecord::status(summary));
    renderer.on_event(Event::status(summary));

    // Append N-MGR-1 notice after normalized vector.
    ctx.push(session::restore_notice_message(wrep, outcome.ending));

    report.resumed = true;
    report.repair_report = std::move(repair);
    report.session_id = sess.session_id;
    return report;
}

RunSessionResult run_session_with_bounds_report(
    const config::Config& cfg,
    Renderer& renderer,
    std::optional<std::string> initial,
    std::shared_ptr<orchestrator::OrchestratorManager> manager,
    SessionBounds bounds) {
    RunSessionResult out;

    renderer.clear_abort();
    std::string init_err;
    if (!renderer.init(&init_err)) {
        out.ok = false;
        out.error = init_err.empty() ? "failed to initialize renderer" : init_err;
        return out;
    }
    renderer.set_thinking_budgets(cfg);
    debug_log::log_session_start(cfg, cfg.ui_mode);

    // Wait briefly if MCP servers are booting asynchronously.
    if (!cfg.mcp_servers.empty()) {
        renderer.set_mcp_state(mcp_boot_state(cfg.mcp_servers.size()));
        if (auto gate = harness::current_mcp_gate(); gate && gate->manager()) {
            auto mgr = gate->manager();
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
            while (!mgr->boot_status().complete && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
            if (mgr->boot_status().complete) {
                (void)harness::set_mcp_manager(mgr);
            }
        }
        renderer.set_mcp_state(mcp_boot_state(cfg.mcp_servers.size()));
    }

    manager::Plan plan;
    auto [system_prompt, plan_warning] = load_system_prompt_with_plan_and_warning(cfg, plan);

    const ResumeIntent intent = resume_intent(plan, cfg);
    manager::ContextEngine ctx = intent.should_load()
                                     ? [&]() {
                                           manager::ContextEngine c(cfg.max_context_tokens);
                                           (void)sync_manager_tool_schema(c, cfg);
                                           return c;
                                       }()
                                     : build_manager_context(cfg, system_prompt);

    auto stats = manager ? manager->stats() : std::make_shared<harness::HarnessStats>();
    ctx.set_stats(stats);

    const config::MonitoringConfig default_mon;
    const config::MonitoringConfig& mon_cfg = cfg.monitoring.has_value() ? *cfg.monitoring : default_mon;
    harness::monitor::HarnessMonitor monitor(stats, mon_cfg);

    auto status_ch = std::make_shared<async::Channel<std::string>>();
    auto event_ch = std::make_shared<async::Channel<Event>>();
    auto steer_arb_ch = std::make_shared<bridge::SteerArbChannel>();
    auto steering_history = std::make_shared<bridge::SharedSteeringHistory>();
    auto orch_steer_hist = std::make_shared<orchestrator::SteeringHistoryStore>();

    orchestrator::set_status_sender(status_ch);
    orchestrator::set_event_sender(event_ch);
    orchestrator::set_steering_history(orch_steer_hist);
    struct BusCleanup {
        ~BusCleanup() { orchestrator::clear_senders(); }
    } bus_cleanup;

    UiTranscript ui_transcript;
    std::vector<SubagentDetail> subagents;

    if (plan_warning.has_value()) {
        surface_plan_warning(renderer, ui_transcript, *plan_warning);
    }

    BootReport boot = boot_if_requested(cfg, plan, ctx, renderer, ui_transcript, subagents);
    if (boot.refused && boot.refusal.has_value()) {
        out.ok = false;
        out.restore_refused = boot.refusal;
        out.error = boot.refusal->display();
        renderer.shutdown();
        return out;
    }

    if (intent.should_load() && !boot.resumed) {
        ctx.set_system_prompt(system_prompt);
    }

    session::CommitPolicy commit_policy{
        std::chrono::milliseconds(cfg.session_commit_min_interval_ms),
        cfg.session_max_bundle_bytes,
        cfg.session_commit_on_tool_result,
    };
    SessionCommitPump commit_pump(session::bundle_dir(plan), boot.session_id, commit_policy);
    auto maybe_commit = [&](CommitTrigger trig,
                            session::ProcessEnding end = session::ProcessEnding::in_progress()) {
        if (!cfg.session_enabled) {
            return;
        }
        (void)commit_pump.maybe_commit(trig, ctx, renderer, ui_transcript, subagents, end);
    };

    auto client = std::make_shared<llm::ChatClient>(llm::ChatClient::from_config(cfg));
    const llm::StreamConfig stream_cfg = llm::StreamConfig::from_config(cfg);

    manager::TurnWatchdog watchdog(bounds.turn_idle, bounds.turn_hard_cap);
    manager::FailureBudget failures(bounds.failure_threshold);

    std::vector<std::string> steer_queue;
    bool steer_abort_requested = false;
    bool execution_paused = false;
    std::vector<std::thread> bg_arb_threads;
    struct ArbJoiner {
        std::vector<std::thread>& threads;
        ~ArbJoiner() {
            for (auto& t : threads) {
                if (t.joinable()) {
                    t.join();
                }
            }
        }
    } arb_joiner{bg_arb_threads};

    // Determine initial goal (restored vs CLI argument vs interactive read_input).
    std::optional<std::string> resume_prompt = boot.resumed ? initial : std::nullopt;
    std::string goal;
    if (boot.resumed) {
        if (ctx.messages().size() > 1 && ctx.messages()[1].content.has_value()) {
            goal = *ctx.messages()[1].content;
        }
        debug_log::log_user_input("restored_goal", goal);
        if (resume_prompt.has_value() && !text_util::trim(*resume_prompt).empty()) {
            debug_log::log_user_input("resume_prompt", *resume_prompt);
            ctx.push(types::Message::user(*resume_prompt));
            ui_transcript.append(UiRecord::user(*resume_prompt));
        }
    } else if (initial.has_value()) {
        goal = *initial;
        debug_log::log_user_input("initial_argument", goal);
        ctx.set_goal(goal);
        ui_transcript.append(UiRecord::user(goal));
    } else {
        for (;;) {
            auto line_opt = renderer.read_input();
            if (!line_opt.has_value()) {
                renderer.shutdown();
                return out;
            }
            const std::string& line = *line_opt;
            if (is_abort_for_renderer(renderer, line)) {
                debug_log::log_user_input("command", line);
                renderer.request_user_exit();
                renderer.shutdown();
                return out;
            }
            if (is_reset_command(line)) {
                debug_log::log_user_input("command", line);
                maybe_commit(CommitTrigger::Reset, session::ProcessEnding::reset());
                handle_reset_command(renderer, ctx, cfg, plan, subagents, ui_transcript);
                steering_history->clear();
                continue;
            }
            std::string_view trimmed = text_util::trim(line);
            if (!trimmed.empty()) {
                goal = std::string(trimmed);
                debug_log::log_user_input("interactive_goal", goal);
                ctx.set_goal(goal);
                ui_transcript.append(UiRecord::user(goal));
                break;
            }
        }
    }

    orchestrator::reset_cancellation();

    auto drain_live_channels = [&]() -> bool {
        bool had = false;
        while (auto msg = status_ch->try_recv()) {
            renderer.on_event(Event::status(*msg));
            had = true;
        }
        while (auto ev = event_ch->try_recv()) {
            if (ev->kind == EventKind::SteerResponse) {
                ui_transcript.append(UiRecord::steer_response(ev->text));
            }
            forward_ui_event(subagents, renderer, *ev);
            had = true;
        }
        auto arb_out = bridge::drain_steer_arbitration_events_with_transcript(
            *steer_arb_ch, renderer, steer_queue, &ui_transcript);
        if (arb_out.abort_turn) {
            steer_abort_requested = true;
            had = true;
        }
        if (arb_out.reset_requested) {
            maybe_commit(CommitTrigger::Reset, session::ProcessEnding::reset());
            handle_reset_command(renderer, ctx, cfg, plan, subagents, ui_transcript);
            steering_history->clear();
            had = true;
        }
        project_then_drain_delegation(renderer, subagents, &ui_transcript);
        if (!cfg.mcp_servers.empty()) {
            renderer.set_mcp_state(mcp_boot_state(cfg.mcp_servers.size()));
        }
        if (had) {
            (void)renderer.flush();
            watchdog.note_progress();
        }
        return had;
    };

    auto handle_polled_input = [&](const std::string& input) -> bool {
        if (is_abort_for_renderer(renderer, input)) {
            debug_log::log_user_input("command", input);
            renderer.request_user_exit();
            return true;
        }
        if (is_reset_command(input)) {
            debug_log::log_user_input("command", input);
            maybe_commit(CommitTrigger::Reset, session::ProcessEnding::reset());
            handle_reset_command(renderer, ctx, cfg, plan, subagents, ui_transcript);
            steering_history->clear();
            return false;
        }
        if (!text_util::trim(input).empty()) {
            debug_log::log_user_input("midflight_steer", input);
            ui_transcript.append(UiRecord::user(input));
            if (orchestrator::has_active_workers()) {
                std::string goal_txt;
                if (ctx.messages().size() >= 2 && ctx.messages()[1].content.has_value()) {
                    goal_txt = *ctx.messages()[1].content;
                }
                bg_arb_threads.push_back(bridge::spawn_steer_arbitration(
                    input, cfg, client, manager, steering_history, steer_arb_ch, stats, goal_txt));
            } else {
                steer_queue.push_back(input);
            }
        }
        return false;
    };

    while (!renderer.aborted() && !renderer.user_exit_requested()) {
        (void)drain_live_channels();
        if (auto polled = renderer.poll_input(); polled.has_value()) {
            if (handle_polled_input(*polled)) {
                break;
            }
        }
        for (auto& s : steer_queue) {
            ctx.push(types::Message::user(std::move(s)));
        }
        steer_queue.clear();

        std::size_t turn_count = 0;
        std::size_t nudge_count = 0;
        std::optional<BoundStopReason> bound_stop_reason;
        const bool plan_present_at_start = plan.exists();

        for (;;) {
            ++turn_count;

            if (take_worker_lifecycle_edge()) {
                project_subagent_pane(subagents, renderer);
                maybe_commit(CommitTrigger::WorkerLifecycle);
            }

            if (turn_count > manager::MAX_TURNS) {
                BoundStopReason reason;
                reason.kind = BoundStopKind::TurnCap;
                reason.limit = manager::MAX_TURNS;
                reason.turn = turn_count;
                async::log_warn("session", "turn budget exhausted: " + reason.text());
                (void)ensure_pairing_at_boundary("before turn-budget exit", ctx, renderer, ui_transcript);
                maybe_commit(CommitTrigger::TurnBoundary);
                bound_stop_reason = std::move(reason);
                break;
            }

            if (renderer.aborted() || renderer.user_exit_requested()) {
                maybe_commit(CommitTrigger::UserAbort, session::ProcessEnding::user_abort());
                break;
            }

            watchdog.rearm();
            (void)drain_live_channels();
            for (auto& s : steer_queue) {
                ctx.push(types::Message::user(std::move(s)));
            }
            steer_queue.clear();

            (void)sync_manager_tool_schema(ctx, cfg);
            if (ctx.should_compact()) {
                const auto comp = ctx.compact_now();
                renderer.on_event(Event::tokens_in(ctx.token_count()));
                surface_compaction_outcome(renderer, ui_transcript, comp, cfg.max_context_tokens);
            } else if (ctx.should_advise_rebirth()) {
                if (ctx.inject_rebirth_advisory_if_needed()) {
                    renderer.on_event(
                        Event::status("context advisory: rebirth recommended (>= 80% budget)"));
                }
            }

            renderer.reset_active_agent();
            renderer.on_event(Event::tokens_in(ctx.token_count()));
            renderer.on_event(Event::status("Running (" + stream_cfg.model + ")"));
            (void)renderer.flush();

            (void)ensure_pairing_at_boundary("before request", ctx, renderer, ui_transcript);

            bridge::RendererSink sink(&renderer, &cfg, client, manager, &subagents, &steer_queue,
                                      steering_history, &ui_transcript, stats);
            if (ctx.messages().size() >= 2 && ctx.messages()[1].content.has_value()) {
                sink.set_main_goal(*ctx.messages()[1].content);
            }

            std::optional<std::vector<types::ToolDef>> wire_tools;
            if (!ctx.tools().empty()) {
                wire_tools = ctx.tools();
            }

            auto cancel_tok = orchestrator::global_cancellation_token();
            llm::ChatResult chat_res;
            {
                orchestrator::pool::CallContext mgr_ctx;
                mgr_ctx.call_class = orchestrator::pool::CallClass::Manager;
                orchestrator::pool::ScopedCallContext scope_ctx(std::move(mgr_ctx));
                chat_res = llm::chat_client_turn(
                    *client, ctx.messages(), stream_cfg, sink, wire_tools, &cancel_tok);
            }
            sink.flush_background_arbitrations();

            if (sink.reset_requested()) {
                maybe_commit(CommitTrigger::Reset, session::ProcessEnding::reset());
                handle_reset_command(renderer, ctx, cfg, plan, subagents, ui_transcript);
                steering_history->clear();
                break;
            }
            if (sink.steer_abort_requested()) {
                steer_abort_requested = true;
            }

            if (auto exp = watchdog.expired(); exp.has_value()) {
                const std::string text =
                    manager::describe_deadline(*exp, bounds.turn_idle, bounds.turn_hard_cap);
                async::log_warn("session", "turn bound reached during backend call: " + text);
                orchestrator::cancel_all();
                BoundStopReason reason;
                reason.kind = BoundStopKind::Deadline;
                reason.deadline_kind = *exp;
                reason.deadline_text = text;
                bound_stop_reason = reason;
                renderer.on_event(Event::message("\n[" + text + "]\n"));
                renderer.on_event(
                    Event::status(std::string(manager::deadline_label(*exp)) + " (Ready)"));
                (void)renderer.flush();
                break;
            }

            if (!chat_res.is_ok()) {
                const auto& err = *chat_res.error;
                if (err.kind == llm::ChatErrorKind::Filtered ||
                    llm::is_content_filter_reason(err.finish_reason)) {
                    const std::string fr =
                        err.finish_reason.empty() ? "content_filter" : err.finish_reason;
                    async::log_warn("session",
                                    "backend filtered the reply (" + fr +
                                        "): stopping Manager turn and waiting for input");
                    renderer.on_event(Event::status("LLM error: " + fr + " (Ready)"));
                    (void)renderer.flush();
                    break;
                }
                const std::string err_text = err.format();
                const std::string_view cat = classify_llm_error(err_text);
                async::log_warn("session", "LLM turn failed (" + std::string(cat) + "): " + err_text);
                renderer.on_event(Event::message(
                    "\n[Error] LLM backend call failed (" + std::string(cat) + "): " + err_text +
                    "\n(Check that your LLM server is running at " + client->backend_url() +
                    " for model `" + stream_cfg.model + "`)"));
                renderer.on_event(Event::status("LLM error: " + std::string(cat) + " (Ready)"));
                (void)renderer.flush();
                break;
            }

            const auto& reply = *chat_res.reply;
            if (reply.outcome == llm::ReplyOutcome::Filtered) {
                const std::string fr = reply.finish_reason.value_or("content_filter");
                renderer.on_event(Event::status("LLM error: " + fr + " (Ready)"));
                (void)renderer.flush();
                break;
            }
            watchdog.note_progress();

            if (renderer.aborted() || renderer.user_exit_requested() ||
                orchestrator::is_globally_cancelled()) {
                break;
            }

            std::vector<types::ToolCall> tool_calls = reply.tool_calls;
            if (tool_calls.empty() && !reply.content.empty()) {
                debug_log::log_user_output("assistant_reply", reply.content);
                if (cfg.enable_xml_rescue) {
                    tool_calls = monitor.rescue_xml(reply.content);
                }
            }

            std::optional<std::string> assistant_content;
            if (!reply.content.empty() || !reply.reasoning.empty() || tool_calls.empty()) {
                assistant_content = reply.content;
            }
            std::optional<std::string> assistant_reasoning;
            if (!reply.reasoning.empty()) {
                assistant_reasoning = reply.reasoning;
            }

            ctx.push(types::Message::assistant(assistant_content, assistant_reasoning, tool_calls));
            maybe_commit(CommitTrigger::TurnBoundary);

            if ((assistant_content.has_value() && !text_util::trim(*assistant_content).empty()) ||
                (assistant_reasoning.has_value() && !text_util::trim(*assistant_reasoning).empty())) {
                ui_transcript.append(UiRecord::assistant(assistant_content, assistant_reasoning));
            }
            (void)renderer.flush();

            for (auto& s : steer_queue) {
                ctx.push(types::Message::user(std::move(s)));
            }
            steer_queue.clear();

            if (tool_calls.empty()) {
                ctx.set_consecutive_rebirths(0);
                (void)sync_manager_tool_schema(ctx, cfg);
                if (ctx.should_compact()) {
                    const auto comp = ctx.compact_now();
                    renderer.on_event(Event::tokens_in(ctx.token_count()));
                    surface_compaction_outcome(
                        renderer, ui_transcript, comp, cfg.max_context_tokens);
                } else if (ctx.should_advise_rebirth()) {
                    if (ctx.inject_rebirth_advisory_if_needed()) {
                        renderer.on_event(
                            Event::status("context advisory: rebirth recommended (>= 80% budget)"));
                    }
                }

                const PlanGate gate = read_plan_gate(plan);
                if (gate.kind == PlanGateKind::Error) {
                    surface_plan_warning(renderer, ui_transcript, gate.error);
                }
                if (!execution_paused && !steer_abort_requested && !renderer.aborted() &&
                    !orchestrator::is_globally_cancelled() &&
                    gate.kind == PlanGateKind::Active && !gate.pending_tasks.empty() &&
                    nudge_count < 5) {
                    ++nudge_count;
                    const std::string pending_str = join_strings(gate.pending_tasks, ", ");
                    renderer.on_event(Event::status(
                        "Auto-nudge (" + std::to_string(nudge_count) +
                        "/5): Plan incomplete (pending: " + pending_str + ")"));
                    (void)renderer.flush();
                    ctx.push(types::Message::user(
                        "(SYSTEM NOTICE: The execution plan has pending tasks: [" + pending_str +
                        "]. If you need to revise the plan based on user instructions, call "
                        "`create_plan` to update it; otherwise, call `delegate_task` to continue "
                        "executing the pending tasks. Do not remain idle.)"));
                    continue;
                }
                break;
            }

            nudge_count = 0;

            const bool all_parallel =
                tool_calls.size() > 1 &&
                std::all_of(tool_calls.begin(), tool_calls.end(), [](const types::ToolCall& tc) {
                    return tc.function.name == tool_names::TOOL_DELEGATE_TASK ||
                           manager::is_read_tool(tc.function.name);
                });

            auto record_tool_outcome = [&](const types::ToolCall& tc,
                                           std::optional<agents::Agent> delegated_agent,
                                           std::optional<std::string> delegated_task,
                                           const std::string& fkey,
                                           const harness::DispatchOutcome& outcome) {
                std::string result_content;
                bool is_error = false;
                if (outcome.is_ok()) {
                    result_content = outcome.ok->content;
                    is_error = outcome.ok->is_error;
                } else {
                    result_content =
                        "ERROR: " + (outcome.err.has_value() ? outcome.err->message()
                                                             : "tool execution failed");
                    is_error = true;
                }

                if (delegated_agent.has_value()) {
                    const std::string tid =
                        delegated_task.value_or(std::string(agents::agent_as_str(*delegated_agent)));
                    if (is_error) {
                        const std::string reason = extract_failure_reason(result_content);
                        orchestrator::DelegationEvent ev;
                        ev.kind = orchestrator::DelegationEventKind::Failed;
                        ev.agent = *delegated_agent;
                        ev.task = delegated_task;
                        ev.reason = reason;
                        update_subagent_lifecycle(subagents, ev);
                        renderer.on_event(Event::make_delegation(ev));
                        ui_transcript.append(UiRecord::task_failed(tid, reason));
                    } else {
                        if (delegated_task.has_value()) {
                            auto co = marker_gated_check_off(
                                plan, std::nullopt, result_content, *delegated_task);
                            if (auto warn = check_off_warning(*delegated_task, co); warn.has_value()) {
                                surface_plan_warning(renderer, ui_transcript, std::move(*warn));
                            }
                        }
                        orchestrator::DelegationEvent ev;
                        ev.kind = orchestrator::DelegationEventKind::Completed;
                        ev.agent = *delegated_agent;
                        ev.task = delegated_task;
                        update_subagent_lifecycle(subagents, ev);
                        renderer.on_event(Event::make_delegation(ev));
                        ui_transcript.append(UiRecord::task_completed(tid));
                    }
                    project_subagent_pane(subagents, renderer);
                    renderer.set_subagents(subagents);
                } else {
                    project_subagent_pane(subagents, renderer);
                    renderer.on_event(Event::tool_result(result_content));
                    ui_transcript.append(UiRecord::tool_result(result_content));
                }

                drain_delegation_events_with_transcript(renderer, subagents, &ui_transcript);
                ctx.push(types::Message::tool(tc.id, result_content));
                maybe_commit(CommitTrigger::ToolResult);

                if (is_error && !(renderer.aborted() || renderer.user_exit_requested() ||
                                  orchestrator::is_globally_cancelled())) {
                    const auto verdict = failures.record_failure(fkey);
                    if (verdict == manager::FailureVerdict::Escalate) {
                        const std::uint32_t cnt = failures.count(fkey);
                        const std::string note = failure_escalation_note(fkey, cnt);
                        async::log_warn("session", "repeated failure escalation for " + fkey);
                        ctx.push(types::Message::user(note));
                        renderer.on_event(Event::status(
                            "repeated failure: " + failure_label(fkey) + " failed " +
                            std::to_string(cnt) + "x (strategy change required)"));
                        ui_transcript.append(UiRecord::status(note));
                    }
                } else if (!is_error) {
                    failures.reset(fkey);
                }
                watchdog.note_progress();
                (void)renderer.flush();
            };

            if (all_parallel) {
                ctx.set_consecutive_rebirths(0);
                maybe_commit(CommitTrigger::PreDispatch);
                struct PendingCall {
                    types::ToolCall tc;
                    std::optional<agents::Agent> delegated_agent;
                    std::optional<std::string> delegated_task;
                    std::string fkey;
                    std::future<harness::DispatchOutcome> fut;
                };
                std::vector<PendingCall> pending_calls;
                pending_calls.reserve(tool_calls.size());

                for (const auto& tc : tool_calls) {
                    const std::string& name = tc.function.name;
                    const Json args_val =
                        Json::try_parse(tc.function.arguments).value_or(Json(tc.function.arguments));

                    std::optional<agents::Agent> del_agent;
                    std::optional<std::string> del_task;
                    if (name == tool_names::TOOL_DELEGATE_TASK && args_val.is_object()) {
                        if (const Json* an = args_val.get("agent_name"); an && an->as_str_opt()) {
                            del_agent = agents::agent_from_str(*an->as_str_opt());
                        }
                        if (const Json* ti = args_val.get("task_id"); ti && ti->as_str_opt()) {
                            del_task = task_id::normalize_task_id(*ti->as_str_opt());
                        }
                    }

                    const std::string fkey = failure_key_for(
                        name, args_val,
                        del_task.has_value() ? std::optional<std::string_view>(*del_task)
                                             : std::nullopt,
                        plan);

                    if (del_agent.has_value()) {
                        orchestrator::DelegationEvent ev;
                        ev.kind = orchestrator::DelegationEventKind::Started;
                        ev.agent = *del_agent;
                        ev.task = del_task;
                        update_subagent_lifecycle(subagents, ev);
                        renderer.set_subagents(subagents);
                        renderer.on_event(Event::make_delegation(ev));
                    } else {
                        const std::string disp = format_tool_call_display(name, args_val);
                        renderer.on_event(Event::tool_call(disp));
                        ui_transcript.append(UiRecord::tool_call(disp));
                    }

                    std::promise<harness::DispatchOutcome> immediate_promise;
                    bool has_immediate = false;
                    if (tc.is_malformed()) {
                        immediate_promise.set_value(harness::DispatchOutcome{
                            harness::ToolResult::err(
                                "ERROR: Invalid or truncated arguments for tool '" + name +
                                "': output was cut off or contained unterminated JSON. Please "
                                "reissue the tool call with complete, valid JSON arguments."),
                            std::nullopt,
                        });
                        has_immediate = true;
                    } else if (!failures.retry_allowed(fkey)) {
                        immediate_promise.set_value(harness::DispatchOutcome{
                            harness::ToolResult::err(failure_refusal_message(fkey, failures.count(fkey))),
                            std::nullopt,
                        });
                        has_immediate = true;
                    } else {
                        const auto iv = monitor.observe_tool(name, args_val);
                        if (iv == harness::monitor::Intervention::Block ||
                            iv == harness::monitor::Intervention::Cut) {
                            immediate_promise.set_value(harness::DispatchOutcome{
                                harness::ToolResult::err(monitor.intervention_error(iv).value_or(
                                    "ERROR: Tool repetition detected for '" + name + "'.")),
                                std::nullopt,
                            });
                            has_immediate = true;
                        }
                    }

                    if (has_immediate) {
                        pending_calls.push_back(PendingCall{
                            tc, del_agent, del_task, fkey, immediate_promise.get_future()});
                    } else {
                        harness::ToolInvocation inv{name, args_val};
                        const auto ws_root = harness::get_workspace_root();
                        const auto mcp_gate = harness::current_mcp_gate();
                        auto fut = std::async(
                            std::launch::async,
                            [inv = std::move(inv), ws_root, mcp_gate]() {
                                harness::ScopedWorkspaceRoot ws_scope(ws_root);
                                harness::ScopedMcpGate mcp_scope(mcp_gate);
                                orchestrator::pool::CallContext mctx;
                                mctx.call_class = orchestrator::pool::CallClass::Manager;
                                orchestrator::pool::ScopedCallContext sc(std::move(mctx));
                                auto tok = orchestrator::global_cancellation_token();
                                return harness::dispatch_manager(inv, &tok);
                            });
                        pending_calls.push_back(
                            PendingCall{tc, del_agent, del_task, fkey, std::move(fut)});
                    }
                }
                (void)renderer.flush();

                for (auto& pc : pending_calls) {
                    if (bound_stop_reason.has_value() || renderer.user_exit_requested()) {
                        break;
                    }
                    harness::DispatchOutcome res;
                    for (;;) {
                        (void)drain_live_channels();
                        if (auto polled = renderer.poll_input(); polled.has_value()) {
                            (void)handle_polled_input(*polled);
                        }
                        if (renderer.user_exit_requested()) {
                            maybe_commit(CommitTrigger::UserAbort,
                                         session::ProcessEnding::user_abort());
                            orchestrator::cancel_all();
                            res = harness::DispatchOutcome{
                                std::nullopt, harness::ToolError::execution("aborted by user")};
                            break;
                        }
                        if (renderer.aborted() || steer_abort_requested ||
                            orchestrator::is_globally_cancelled()) {
                            orchestrator::cancel_all();
                            res = harness::DispatchOutcome{
                                std::nullopt, harness::ToolError::execution("aborted")};
                            break;
                        }
                        if (auto exp = watchdog.expired(); exp.has_value()) {
                            const std::string text = manager::describe_deadline(
                                *exp, bounds.turn_idle, bounds.turn_hard_cap);
                            orchestrator::cancel_all();
                            bound_stop_reason = BoundStopReason{
                                BoundStopKind::Deadline, *exp, text, 0, 0};
                            res = harness::DispatchOutcome{
                                std::nullopt, harness::ToolError::execution(text)};
                            break;
                        }
                        if (pc.fut.wait_for(std::chrono::milliseconds(20)) ==
                            std::future_status::ready) {
                            res = pc.fut.get();
                            break;
                        }
                    }
                    record_tool_outcome(pc.tc, pc.delegated_agent, pc.delegated_task, pc.fkey, res);
                }
            } else {
                for (const auto& tc : tool_calls) {
                    if (bound_stop_reason.has_value() || renderer.aborted() ||
                        renderer.user_exit_requested()) {
                        break;
                    }
                    const std::string& name = tc.function.name;
                    const Json args_val =
                        Json::try_parse(tc.function.arguments).value_or(Json(tc.function.arguments));

                    std::optional<agents::Agent> del_agent;
                    std::optional<std::string> del_task;
                    if (name == tool_names::TOOL_DELEGATE_TASK && args_val.is_object()) {
                        if (const Json* an = args_val.get("agent_name"); an && an->as_str_opt()) {
                            del_agent = agents::agent_from_str(*an->as_str_opt());
                        }
                        if (const Json* ti = args_val.get("task_id"); ti && ti->as_str_opt()) {
                            del_task = task_id::normalize_task_id(*ti->as_str_opt());
                        }
                    }

                    const std::string fkey = failure_key_for(
                        name, args_val,
                        del_task.has_value() ? std::optional<std::string_view>(*del_task)
                                             : std::nullopt,
                        plan);

                    if (del_agent.has_value()) {
                        orchestrator::DelegationEvent ev;
                        ev.kind = orchestrator::DelegationEventKind::Started;
                        ev.agent = *del_agent;
                        ev.task = del_task;
                        update_subagent_lifecycle(subagents, ev);
                        renderer.set_subagents(subagents);
                        renderer.on_event(Event::make_delegation(ev));
                    } else {
                        const std::string disp = format_tool_call_display(name, args_val);
                        renderer.on_event(Event::tool_call(disp));
                        ui_transcript.append(UiRecord::tool_call(disp));
                    }
                    (void)renderer.flush();
                    project_then_drain_delegation(renderer, subagents, &ui_transcript);

                    if (name == tool_names::TOOL_REBIRTH) {
                        if (ctx.consecutive_rebirths() > 0) {
                            const std::string err_msg =
                                "ERROR: Rebirth checkpoint was already applied. Make progress "
                                "before invoking rebirth again.";
                            renderer.on_event(Event::tool_result(err_msg));
                            ctx.push(types::Message::tool(tc.id, err_msg));
                            maybe_commit(CommitTrigger::ToolResult);
                            continue;
                        }
                        std::optional<std::string> summary;
                        if (const Json* sj = args_val.get("summary"); sj && sj->as_str_opt()) {
                            summary = std::string(*sj->as_str_opt());
                        }
                        if (!summary.has_value()) {
                            const std::string err_msg =
                                "ERROR: rebirth requires a `summary` string argument";
                            renderer.on_event(Event::tool_result(err_msg));
                            ctx.push(types::Message::tool(tc.id, err_msg));
                            maybe_commit(CommitTrigger::ToolResult);
                            continue;
                        }
                        ctx.perform_rebirth(*summary);
                        renderer.on_event(Event::tokens_in(ctx.token_count()));
                        renderer.on_event(Event::status("rebirth checkpoint applied"));
                        ui_transcript.append(UiRecord::status("Rebirth checkpoint applied."));
                        const PlanGate gate = read_plan_gate(plan);
                        std::string cont;
                        if (gate.kind == PlanGateKind::Active && !gate.pending_tasks.empty()) {
                            cont = "(SYSTEM: Rebirth checkpoint accepted. Conversation history has "
                                   "been compacted. Active pending tasks: [" +
                                   join_strings(gate.pending_tasks, ", ") +
                                   "]. Proceed immediately with delegating or executing them.)";
                        } else {
                            cont = "(SYSTEM: Rebirth checkpoint accepted. Conversation history has "
                                   "been compacted. Proceed immediately with delivering your final "
                                   "synthesis to the user.)";
                        }
                        ctx.push(types::Message::user(std::move(cont)));
                        commit_pump.reset_ceiling_latch();
                        maybe_commit(CommitTrigger::Rebirth);
                        (void)renderer.flush();
                        break;
                    }

                    ctx.set_consecutive_rebirths(0);

                    if (tc.is_malformed()) {
                        record_tool_outcome(
                            tc, del_agent, del_task, fkey,
                            harness::DispatchOutcome{
                                harness::ToolResult::err(
                                    "ERROR: Invalid or truncated arguments for tool '" + name +
                                    "': output was cut off or contained unterminated JSON."),
                                std::nullopt,
                            });
                        continue;
                    }
                    if (!failures.retry_allowed(fkey)) {
                        record_tool_outcome(
                            tc, del_agent, del_task, fkey,
                            harness::DispatchOutcome{
                                harness::ToolResult::err(
                                    failure_refusal_message(fkey, failures.count(fkey))),
                                std::nullopt,
                            });
                        continue;
                    }
                    const auto iv = monitor.observe_tool(name, args_val);
                    if (iv == harness::monitor::Intervention::Block ||
                        iv == harness::monitor::Intervention::Cut) {
                        record_tool_outcome(
                            tc, del_agent, del_task, fkey,
                            harness::DispatchOutcome{
                                harness::ToolResult::err(monitor.intervention_error(iv).value_or(
                                    "ERROR: Tool repetition detected for '" + name + "'.")),
                                std::nullopt,
                            });
                        continue;
                    }

                    harness::ToolInvocation inv{name, args_val};
                    maybe_commit(CommitTrigger::PreDispatch);
                    const auto ws_root = harness::get_workspace_root();
                    const auto mcp_gate = harness::current_mcp_gate();
                    auto fut = std::async(
                        std::launch::async,
                        [inv = std::move(inv), ws_root, mcp_gate]() {
                            harness::ScopedWorkspaceRoot ws_scope(ws_root);
                            harness::ScopedMcpGate mcp_scope(mcp_gate);
                            orchestrator::pool::CallContext mctx;
                            mctx.call_class = orchestrator::pool::CallClass::Manager;
                            orchestrator::pool::ScopedCallContext sc(std::move(mctx));
                            auto tok = orchestrator::global_cancellation_token();
                            return harness::dispatch_manager(inv, &tok);
                        });

                    harness::DispatchOutcome res;
                    for (;;) {
                        (void)drain_live_channels();
                        if (auto polled = renderer.poll_input(); polled.has_value()) {
                            (void)handle_polled_input(*polled);
                        }
                        if (renderer.user_exit_requested()) {
                            maybe_commit(CommitTrigger::UserAbort,
                                         session::ProcessEnding::user_abort());
                            orchestrator::cancel_all();
                            res = harness::DispatchOutcome{
                                std::nullopt, harness::ToolError::execution("aborted by user")};
                            break;
                        }
                        if (renderer.aborted() || steer_abort_requested ||
                            orchestrator::is_globally_cancelled()) {
                            orchestrator::cancel_all();
                            (void)fut.wait_for(std::chrono::milliseconds(500));
                            res = harness::DispatchOutcome{
                                std::nullopt, harness::ToolError::execution("aborted")};
                            break;
                        }
                        if (auto exp = watchdog.expired(); exp.has_value()) {
                            const std::string text = manager::describe_deadline(
                                *exp, bounds.turn_idle, bounds.turn_hard_cap);
                            orchestrator::cancel_all();
                            bound_stop_reason = BoundStopReason{
                                BoundStopKind::Deadline, *exp, text, 0, 0};
                            (void)fut.wait_for(std::chrono::milliseconds(500));
                            res = harness::DispatchOutcome{
                                std::nullopt, harness::ToolError::execution(text)};
                            break;
                        }
                        if (fut.wait_for(std::chrono::milliseconds(20)) ==
                            std::future_status::ready) {
                            res = fut.get();
                            break;
                        }
                    }

                    record_tool_outcome(tc, del_agent, del_task, fkey, res);
                    if (name == tool_names::TOOL_PAUSE_EXECUTION && res.is_ok() && !res.ok->is_error) {
                        execution_paused = true;
                    }
                }
            }

            (void)ensure_pairing_at_boundary("after tool round", ctx, renderer, ui_transcript);

            if (plan_present_at_start && !plan.exists() &&
                std::filesystem::is_regular_file(plan.latest_archive_path())) {
                maybe_commit(CommitTrigger::PlanArchived, session::ProcessEnding::plan_archived());
            } else {
                maybe_commit(CommitTrigger::TurnBoundary);
            }

            if (bound_stop_reason.has_value() || renderer.user_exit_requested()) {
                break;
            }

            if (!tool_calls.empty()) {
                (void)sync_manager_tool_schema(ctx, cfg);
                if (ctx.should_compact()) {
                    const auto comp = ctx.compact_now();
                    renderer.on_event(Event::tokens_in(ctx.token_count()));
                    surface_compaction_outcome(
                        renderer, ui_transcript, comp, cfg.max_context_tokens);
                } else if (ctx.should_advise_rebirth()) {
                    if (ctx.inject_rebirth_advisory_if_needed()) {
                        renderer.on_event(
                            Event::status("context advisory: rebirth recommended (>= 80% budget)"));
                    }
                }
                if (plan.exists() && plan.is_complete()) {
                    ctx.push(types::Message::user(
                        "(SYSTEM NOTICE: All execution plan tasks are now COMPLETE [x]. "
                        "Verify final deliverables, archive the completed plan with "
                        "`archive_current_plan`, and present a clear final summary.)"));
                }
            }
        }

        if (bound_stop_reason.has_value()) {
            const std::string text = bound_stop_reason->text();
            ctx.push(types::Message::user(
                "(SYSTEM NOTICE: the previous turn was terminated by a session execution bound: " +
                text + ")"));
            renderer.on_event(Event::message("\n[" + text + "]\n"));
            renderer.on_event(
                Event::status(std::string(bound_stop_reason->label()) + " (Ready)"));
            ui_transcript.append(UiRecord::status(text));
            out.report.stops.push_back(std::move(*bound_stop_reason));
            maybe_commit(CommitTrigger::TurnBoundary);
            (void)renderer.flush();
        }

        if (steer_abort_requested && !renderer.user_exit_requested()) {
            steer_abort_requested = false;
            execution_paused = true;
            renderer.on_event(Event::status(
                "Steering redirection: aborted current turn, execution paused (Ready)"));
            ui_transcript.append(UiRecord::status("aborted by steering redirection"));
            (void)renderer.flush();
            if (!steer_queue.empty()) {
                for (auto& s : steer_queue) {
                    ctx.push(types::Message::user(std::move(s)));
                }
                steer_queue.clear();
                maybe_commit(CommitTrigger::TurnBoundary);
                continue;
            }
        }

        if (renderer.aborted() || renderer.user_exit_requested()) {
            break;
        }

        if (!steer_queue.empty()) {
            for (auto& s : steer_queue) {
                ctx.push(types::Message::user(std::move(s)));
            }
            steer_queue.clear();
            maybe_commit(CommitTrigger::TurnBoundary);
            continue;
        }

        auto next_line = renderer.read_input();
        if (!next_line.has_value()) {
            break;
        }
        if (is_abort_for_renderer(renderer, *next_line)) {
            debug_log::log_user_input("command", *next_line);
            renderer.request_user_exit();
            break;
        }
        if (is_reset_command(*next_line)) {
            debug_log::log_user_input("command", *next_line);
            maybe_commit(CommitTrigger::Reset, session::ProcessEnding::reset());
            handle_reset_command(renderer, ctx, cfg, plan, subagents, ui_transcript);
            steering_history->clear();
            continue;
        }
        if (!text_util::trim(*next_line).empty()) {
            execution_paused = false;
            debug_log::log_user_input("interactive_input", *next_line);
            ctx.push(types::Message::user(*next_line));
            ui_transcript.append(UiRecord::user(*next_line));
            maybe_commit(CommitTrigger::TurnBoundary);
        }
    }

    if (renderer.aborted() || renderer.user_exit_requested()) {
        maybe_commit(CommitTrigger::UserAbort, session::ProcessEnding::user_abort());
    } else {
        maybe_commit(CommitTrigger::CleanExit, session::ProcessEnding::clean_tail());
    }

    renderer.on_event(Event::done());
    (void)renderer.flush();
    renderer.shutdown();
    return out;
}

RunSessionResult run_session_with_bounds(
    const config::Config& cfg,
    Renderer& renderer,
    std::optional<std::string> initial,
    std::shared_ptr<orchestrator::OrchestratorManager> manager,
    SessionBounds bounds) {
    return run_session_with_bounds_report(
        cfg, renderer, std::move(initial), std::move(manager), bounds);
}

RunSessionResult run_session(
    const config::Config& cfg,
    Renderer& renderer,
    std::optional<std::string> initial,
    std::shared_ptr<orchestrator::OrchestratorManager> manager) {
    return run_session_with_bounds(
        cfg, renderer, std::move(initial), std::move(manager), SessionBounds::from_config(cfg));
}

} // namespace marmel::ui::session_runner

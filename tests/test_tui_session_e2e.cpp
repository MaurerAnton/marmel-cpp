// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive TUI interaction, TestBackend rendering, keybinding, confirm
// overlay isolation, MCP/steer-trace live state, degradation breakpoint, and
// multi-turn session runner end-to-end tests over MockHttpServer.

#include "common/mock_http_server.hpp"
#include "common/test_harness.hpp"
#include "common/test_scratch.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "marmel/config.hpp"
#include "marmel/harness/fs.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/manager/loop.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/session/session.hpp"
#include "marmel/ui/raw.hpp"
#include "marmel/ui/session.hpp"
#include "marmel/ui/tui/backend.hpp"
#include "marmel/ui/tui/layout.hpp"
#include "marmel/ui/tui/state.hpp"
#include "marmel/ui/tui/tui.hpp"

using namespace marmel;
using namespace marmel::ui;
using namespace marmel::ui::tui;
using namespace marmel::test;

namespace {

KeyEvent make_ctrl_key(char c) {
    return KeyEvent::ctrl(c);
}

KeyEvent make_f_key(std::uint8_t n) {
    return KeyEvent::fn_key(n);
}

void type_and_submit(TuiRenderer& tui, std::string_view text, std::optional<std::string>* out = nullptr) {
    for (char ch : text) {
        (void)tui.handle_terminal_event(
            TerminalEvent::from_key(KeyEvent::character(static_cast<char32_t>(ch))));
    }
    auto res = tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Enter)));
    if (out) *out = std::move(res);
}

} // namespace

MARMEL_TEST(tui_keybindings_modes_disarm_and_input_pageup_noop) {
    auto tb = std::make_unique<TestBackend>(120, 40);
    TestBackend* tb_ptr = tb.get();
    TuiRenderer tui(std::move(tb));
    ASSERT_TRUE(tui.init());

    // View mode switching via F2..F5 and Ctrl+P / Ctrl+A
    (void)tui.handle_terminal_event(TerminalEvent::from_key(make_f_key(4)));
    ASSERT_EQ(tui.view_mode(), ViewMode::Plan);
    (void)tui.handle_terminal_event(TerminalEvent::from_key(make_f_key(5)));
    ASSERT_EQ(tui.view_mode(), ViewMode::Workers);
    (void)tui.handle_terminal_event(TerminalEvent::from_key(make_f_key(3)));
    ASSERT_EQ(tui.view_mode(), ViewMode::Transcript);

    // Ctrl+P toggles Plan panel on; Ctrl+A adds Workers panel -> Split!
    (void)tui.handle_terminal_event(TerminalEvent::from_key(make_ctrl_key('p')));
    ASSERT_TRUE(tui.show_plan_panel());
    (void)tui.handle_terminal_event(TerminalEvent::from_key(make_ctrl_key('a')));
    ASSERT_TRUE(tui.show_subagent_panel());
    ASSERT_EQ(tui.view_mode(), ViewMode::Split);

    // Tab cycles focus across panes in Split mode
    tui.set_focus(FocusPane::Input);
    (void)tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Tab)));
    ASSERT_NE(tui.focus(), FocusPane::Input);

    // PageUp / PageDown MUST be a strict no-op when FocusPane::Input is focused!
    tui.set_focus(FocusPane::Input);
    for (int i = 0; i < 60; ++i) {
        tui.on_event(Event::message("Line " + std::to_string(i)));
    }
    ASSERT_TRUE(tui.force_flush());
    const std::uint16_t scroll_before = tui.chat_scroll();
    (void)tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::PageUp)));
    ASSERT_EQ(tui.chat_scroll(), scroll_before);
    ASSERT_TRUE(tui.follow());

    // Bare 'e' and Ctrl+E were removed upstream -> must NOT toggle anything on non-Input pane
    tui.set_focus(FocusPane::Transcript);
    const ViewMode mode_before = tui.view_mode();
    const bool thought_before = tui.show_thought();
    (void)tui.handle_terminal_event(TerminalEvent::from_key(make_ctrl_key('e')));
    ASSERT_EQ(tui.view_mode(), mode_before);
    ASSERT_EQ(tui.show_thought(), thought_before);

    // Esc arms abort; Ctrl+T disarms abort without exiting; Esc twice exits!
    (void)tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Esc)));
    ASSERT_TRUE(tui.is_abort_armed());
    ASSERT_EQ(tui.overlay(), OverlayState::Confirm);

    (void)tui.handle_terminal_event(TerminalEvent::from_key(make_ctrl_key('t')));
    ASSERT_FALSE(tui.is_abort_armed());
    ASSERT_FALSE(tui.user_exit_requested());

    (void)tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Esc)));
    ASSERT_TRUE(tui.is_abort_armed());
    (void)tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Esc)));
    ASSERT_TRUE(tui.user_exit_requested());

    (void)tb_ptr;
}

MARMEL_TEST(tui_confirm_cancel_worker_isolation_cancel_all_and_reset_spelling) {
    orchestrator::clear_all_workers_for_test();

    async::CancelToken tok_a;
    async::CancelToken tok_b;
    auto ga = orchestrator::register_active_worker_with_token("coder", "t-1", "task 1", tok_a);
    auto gb = orchestrator::register_active_worker_with_token("researcher", "t-2", "task 2", tok_b);

    auto tb = std::make_unique<TestBackend>(120, 40);
    TestBackend* tb_ptr = tb.get();
    TuiRenderer tui(std::move(tb));
    ASSERT_TRUE(tui.init());

    SubagentDetail sa;
    sa.name = ga.key();
    sa.task_id = "t-1";
    sa.is_active = true;
    SubagentDetail sb;
    sb.name = gb.key();
    sb.task_id = "t-2";
    sb.is_active = true;
    tui.set_subagents({sa, sb});

    // 1. Ctrl+X on Workers pane opens ConfirmAction::CancelWorker naming ONLY selected worker!
    // set_subagents({sa, sb}) auto-selects the most recently activated worker (gb).
    tui.set_view_mode(ViewMode::Workers);
    tui.set_focus(FocusPane::Workers);
    (void)tui.handle_terminal_event(TerminalEvent::from_key(make_ctrl_key('x')));
    ASSERT_EQ(tui.overlay(), OverlayState::Confirm);
    ASSERT_EQ(tui.confirm_action().value(), ConfirmAction::CancelWorker);
    ASSERT_TRUE(tui.force_flush());
    ASSERT_CONTAINS(tb_ptr->last_buffer().dump_plain_text(), gb.key());

    // Confirming 'y' cancels ONLY gb, NEVER ga!
    (void)tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::character('y')));
    ASSERT_TRUE(tok_b.is_cancelled());
    ASSERT_FALSE(tok_a.is_cancelled());

    // 2. /cancel-all opens ConfirmAction::CancelAll and cancels remaining active worker ga
    tui.set_focus(FocusPane::Input);
    type_and_submit(tui, "/cancel-all");
    ASSERT_EQ(tui.confirm_action().value(), ConfirmAction::CancelAll);
    (void)tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::character('y')));
    ASSERT_TRUE(tok_a.is_cancelled());

    // 3. /reset-plan preserves exact spelling "/reset-plan" on confirmation!
    std::optional<std::string> emitted;
    type_and_submit(tui, "/reset-plan", &emitted);
    ASSERT_FALSE(emitted.has_value());
    ASSERT_EQ(tui.confirm_action().value(), ConfirmAction::Reset);
    ASSERT_TRUE(tui.force_flush());
    ASSERT_CONTAINS(tb_ptr->last_buffer().dump_plain_text(), "/reset-plan");

    auto confirmed = tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::character('y')));
    ASSERT_TRUE(confirmed.has_value());
    ASSERT_EQ(*confirmed, "/reset-plan");

    orchestrator::clear_all_workers_for_test();
}

MARMEL_TEST(tui_mcp_state_per_role_thinking_budgets_steer_refresh_and_restore_announce) {
    orchestrator::notice::clear_all_notices_for_test();

    auto tb = std::make_unique<TestBackend>(140, 44);
    TestBackend* tb_ptr = tb.get();
    TuiRenderer tui(std::move(tb));
    ASSERT_TRUE(tui.init());

    // Per-role thinking budget setup
    config::Config cfg;
    cfg.max_thinking_tokens = 4096;
    cfg.orchestration.specialists["coder"].max_thinking_tokens = 12345;
    tui.set_thinking_budgets(cfg);

    // MCP live state badge
    tui.set_mcp_state(McpState{McpStateKind::Starting, 2, 1, {}});

    // Steer trace refresh: post notice -> note_steer(Queued) -> worker replies -> render refreshes to Delivered!
    orchestrator::notice::SteerNotice n;
    n.notice_id = "notice-ui-1";
    n.target_worker = "coder-t-1";
    n.user_inquiry = "ETA?";
    n.created_at_ms = orchestrator::notice::notice_now_ms();
    orchestrator::notice::post_notice_to_worker(n);

    SteerTrace trace;
    trace.stage = SteerStage::Queued;
    trace.text = "ETA?";
    trace.target = "coder-t-1";
    trace.notice_id = "notice-ui-1";
    tui.note_steer(trace);
    ASSERT_EQ(tui.steer_traces().size(), 1U);
    ASSERT_EQ(tui.steer_traces()[0].stage, SteerStage::Queued);

    ASSERT_TRUE(orchestrator::notice::record_worker_reply_for_notice(
        "notice-ui-1", "coder-t-1", "2 minutes").is_ok());

    SubagentDetail sub;
    sub.name = "coder-t-1";
    sub.task_id = "t-1";
    sub.is_active = true;
    sub.paused = true;
    sub.thinking = "Analyzing module layout carefully...";
    tui.set_subagents({sub});
    tui.set_view_mode(ViewMode::Split);

    ASSERT_TRUE(tui.force_flush());
    ASSERT_EQ(tui.steer_traces()[0].stage, SteerStage::Delivered);

    const std::string frame = tb_ptr->last_buffer().dump_plain_text();
    ASSERT_CONTAINS(frame, "coder-t-1");

    // announce_restore includes [NonRestorableKind] prefix
    session::RepairReport rep;
    rep.notices.push_back(session::NonRestorableNotice{
        session::NonRestorableKind::PtyProcess,
        "coder-t-1",
        "PTY may still be mutating files",
    });
    tui.announce_restore(rep);
    bool found_kind = false;
    for (const auto& m : tui.messages()) {
        if (m.find("[PtyProcess]") != std::string::npos) {
            found_kind = true;
            break;
        }
    }
    ASSERT_TRUE(found_kind);

    // Layout degradation matrix across all breakpoints never crashes or underflows
    UiView v;
    v.mode = ViewMode::Split;
    v.plan_visible = true;
    v.workers_visible = true;
    const std::pair<std::uint16_t, std::uint16_t> sizes[] = {
        {39, 10}, {40, 9}, {40, 10}, {60, 18}, {80, 24},
        {89, 24}, {90, 24}, {120, 19}, {120, 20}, {160, 50},
    };
    for (auto [w, h] : sizes) {
        Buffer buf({0, 0, w, h});
        tui.render_into(buf, nullptr);
        ASSERT_EQ(buf.area().width, w);
        ASSERT_EQ(buf.area().height, h);
    }

    orchestrator::notice::clear_all_notices_for_test();
}

MARMEL_TEST(session_e2e_plan_delegate_checkoff_archive_and_deadline_wording) {
    TempDir ws("sess_full_lifecycle");
    harness::ScopedWorkspaceRoot ws_guard(ws.path());
    orchestrator::clear_all_workers_for_test();
    session::reset_commit_cache_for_test();

    // 1. Deadline wording invariant: HardCap MUST say "turn deadline", NEVER "hard cap"!
    const std::string hc_msg = manager::describe_deadline(
        manager::DeadlineKind::HardCap,
        std::chrono::seconds(600),
        std::chrono::seconds(3600));
    ASSERT_CONTAINS(hc_msg, "turn deadline");
    ASSERT_TRUE(hc_msg.find("hard cap") == std::string::npos);
    ASSERT_EQ(manager::TASK_FAILURE_ESCALATION_THRESHOLD, 2U);

    // 2. TurnWatchdog time_to_idle_limit returns idle remaining independent of hard cap
    manager::TurnWatchdog wd(std::chrono::seconds(10), std::chrono::seconds(5));
    ASSERT_TRUE(wd.time_to_idle_limit() > std::chrono::seconds(7));

    // 3. Multi-turn Manager -> live Coder specialist -> check-off -> archive E2E over MockHttpServer!
    // Enable MARMEL_LIVE_TEST so delegate_task executes the full live specialist fix-loop!
    struct LiveTestEnvGuard {
        LiveTestEnvGuard() { ::setenv("MARMEL_LIVE_TEST", "1", 1); }
        ~LiveTestEnvGuard() { ::unsetenv("MARMEL_LIVE_TEST"); }
    } live_env_guard;

    std::atomic<int> mgr_turn{0};
    std::atomic<int> spec_turn{0};
    std::atomic<bool> saw_all_complete_notice{false};
    MockHttpServer srv([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";

        if (req.body.find("All execution plan tasks are now COMPLETE") != std::string::npos) {
            saw_all_complete_notice.store(true);
        }

        // Distinguish specialist turn (receives "Write deliverable.txt containing DONE" as user goal
        // and has write_file in tools) from Manager turn (has delegate_task in tools).
        const bool is_manager = req.body.find("\"delegate_task\"") != std::string::npos;
        if (!is_manager) {
            const int st = ++spec_turn;
            if (st == 1) {
                r.stream_chunks = {make_sse_tool_call_response(
                    "spec_1", "write_file",
                    R"({"path":"deliverable.txt","content":"DONE\n"})")};
            } else {
                r.stream_chunks = {make_sse_chat_response(
                    "Created deliverable.txt.\nMISSION COMPLETE [t-001]")};
            }
            return r;
        }

        const int mt = ++mgr_turn;
        if (mt == 1) {
            r.stream_chunks = {make_sse_tool_call_response(
                "mgr_1", "create_plan",
                R"({"plan_markdown":"# Execution Plan\n- [ ] t-001: Create deliverable.txt (no-validate) (coder)\n"})")};
        } else if (mt == 2) {
            r.stream_chunks = {make_sse_tool_call_response(
                "mgr_2", "delegate_task",
                R"({"agent_name":"coder","task_id":"t-001","prompt":"Write deliverable.txt containing DONE"})")};
        } else if (mt == 3) {
            r.stream_chunks = {make_sse_tool_call_response(
                "mgr_3", "archive_current_plan", R"({})")};
        } else {
            r.stream_chunks = {make_sse_chat_response("Plan completed and archived cleanly.")};
        }
        return r;
    });

    config::Config cfg;
    cfg.backend_url = srv.v1_url();
    cfg.model = "lifecycle-model";
    cfg.max_context_tokens = 65536;
    cfg.orchestration.specialists["planner"].enable_validator = false;
    cfg.orchestration.specialists["coder"].enable_validator = false;
    cfg.session_enabled = true;
    config::set_active(cfg);
    session_runner::set_resume_request(false, true);

    std::ostringstream raw_out;
    raw::RawRenderer renderer(&raw_out);
    auto orch = std::make_shared<orchestrator::OrchestratorManager>(cfg);
    orchestrator::set_global_orchestrator(orch);

    auto res = session_runner::run_session(
        cfg, renderer, std::string("Create deliverable.txt via plan"), orch);
    ASSERT_TRUE(res.ok);
    ASSERT_TRUE(saw_all_complete_notice.load());
    ASSERT_CONTAINS(raw_out.str(), "Plan completed and archived cleanly.");
    ASSERT_TRUE(std::filesystem::exists(ws.path() / "deliverable.txt"));

    const manager::Plan plan;
    ASSERT_FALSE(plan.exists()); // Archived!
    ASSERT_TRUE(std::filesystem::exists(plan.latest_archive_path()));

    config::clear_active();
    orchestrator::clear_all_workers_for_test();
    session_runner::set_resume_request(false, false);
}

MARMEL_TEST(session_pause_execution_rebirth_guard_and_turn_cap_e2e) {
    // Part A: model-invoked pause_execution is FORBIDDEN (execution control belongs to user),
    //         so auto-nudge still runs all 5 nudges when plan has pending tasks!
    {
        TempDir ws("session_pause_e2e");
        harness::ScopedWorkspaceRoot ws_guard(ws.path());
        orchestrator::clear_all_workers_for_test();

        const manager::Plan plan;
        ASSERT_TRUE(plan.create("# Plan\n- [ ] t-001: Pending work awaiting user\n"));

        std::atomic<int> calls{0};
        std::atomic<bool> saw_forbidden_error{false};
        MockHttpServer srv([&](const HttpRequest& req) -> HttpResponse {
            const int n = ++calls;
            if (req.body.find("execution control belongs to the user") != std::string::npos) {
                saw_forbidden_error.store(true);
            }
            HttpResponse r;
            r.status = 200;
            r.content_type = "text/event-stream";
            if (n == 1) {
                r.stream_chunks = {make_sse_tool_call_response(
                    "call_pause", "pause_execution",
                    R"({"reason":"Waiting for user decision on API key"})")};
            } else {
                r.stream_chunks = {make_sse_chat_response(
                    "Waiting for input.", "", "stop")};
            }
            return r;
        });

        config::Config cfg;
        cfg.backend_url = srv.v1_url();
        cfg.model = "mgr-model";
        cfg.max_context_tokens = 65536;
        cfg.session_enabled = false;
        config::set_active(cfg);
        session_runner::set_resume_request(false, true);

        std::ostringstream out;
        raw::RawRenderer renderer(&out);
        auto orch = std::make_shared<orchestrator::OrchestratorManager>(cfg);
        orchestrator::set_global_orchestrator(orch);

        auto res = session_runner::run_session(cfg, renderer, std::string("Continue plan"), orch);
        ASSERT_TRUE(res.ok);
        ASSERT_TRUE(saw_forbidden_error.load());
        ASSERT_CONTAINS(out.str(), "execution control belongs to the user");
        // 1 forbidden tool call + 1 idle reply + 5 auto-nudges = 7 backend turns
        ASSERT_EQ(calls.load(), 7);
        config::clear_active();
    }

    // Part B: rebirth executes cleanly once, then consecutive rebirth is rejected by guard
    {
        TempDir ws("session_rebirth_e2e");
        harness::ScopedWorkspaceRoot ws_guard(ws.path());
        orchestrator::clear_all_workers_for_test();

        std::atomic<int> calls{0};
        std::atomic<bool> saw_rebirth_guard_error{false};
        MockHttpServer srv([&](const HttpRequest& req) -> HttpResponse {
            const int n = ++calls;
            if (req.body.find("Rebirth checkpoint was already applied") != std::string::npos) {
                saw_rebirth_guard_error.store(true);
            }
            HttpResponse r;
            r.status = 200;
            r.content_type = "text/event-stream";
            if (n == 1) {
                r.stream_chunks = {make_sse_tool_call_response(
                    "call_rb1", "rebirth", R"({"summary":"Compacted after phase 1."})")};
            } else if (n == 2) {
                r.stream_chunks = {make_sse_tool_call_response(
                    "call_rb2", "rebirth", R"({"summary":"Second immediate rebirth."})")};
            } else {
                r.stream_chunks = {make_sse_chat_response("Proceeding with real work.", "", "stop")};
            }
            return r;
        });

        config::Config cfg;
        cfg.backend_url = srv.v1_url();
        cfg.model = "mgr-model";
        cfg.max_context_tokens = 65536;
        cfg.session_enabled = false;
        config::set_active(cfg);
        session_runner::set_resume_request(false, true);

        std::ostringstream out;
        raw::RawRenderer renderer(&out);
        auto orch = std::make_shared<orchestrator::OrchestratorManager>(cfg);
        orchestrator::set_global_orchestrator(orch);

        auto res = session_runner::run_session(cfg, renderer, std::string("Compact and proceed"), orch);
        ASSERT_TRUE(res.ok);
        ASSERT_EQ(calls.load(), 3);
        ASSERT_TRUE(saw_rebirth_guard_error.load());
        config::clear_active();
    }

    // Part C: SessionBounds hard-cap deadline & failure-budget enforcement end-to-end
    {
        TempDir ws("session_bounds_e2e");
        harness::ScopedWorkspaceRoot ws_guard(ws.path());
        orchestrator::clear_all_workers_for_test();

        std::atomic<int> calls{0};
        MockHttpServer srv([&](const HttpRequest&) -> HttpResponse {
            const int n = ++calls;
            HttpResponse r;
            r.status = 200;
            r.content_type = "text/event-stream";
            r.initial_delay = std::chrono::milliseconds(300);
            r.stream_chunks = {make_sse_tool_call_response(
                "call_bd_" + std::to_string(n), "list_directory", R"({"path":"."})")};
            return r;
        });

        config::Config cfg;
        cfg.backend_url = srv.v1_url();
        cfg.model = "mgr-model";
        cfg.max_context_tokens = 65536;
        cfg.session_enabled = false;
        config::set_active(cfg);
        session_runner::set_resume_request(false, true);

        std::ostringstream out;
        raw::RawRenderer renderer(&out);
        auto orch = std::make_shared<orchestrator::OrchestratorManager>(cfg);
        orchestrator::set_global_orchestrator(orch);

        session_runner::SessionBounds bounds = session_runner::SessionBounds::from_config(cfg);
        bounds.turn_idle = std::chrono::milliseconds(5000);
        bounds.turn_hard_cap = std::chrono::milliseconds(150);
        auto res = session_runner::run_session_with_bounds_report(
            cfg, renderer, std::string("Hit turn deadline"), orch, bounds);
        ASSERT_FALSE(res.report.stops.empty());
        ASSERT_EQ(res.report.stops[0].kind, session_runner::BoundStopKind::Deadline);
        ASSERT_EQ(res.report.stops[0].deadline_kind, manager::DeadlineKind::HardCap);
        ASSERT_EQ(calls.load(), 1);
        orchestrator::reset_cancellation();
        config::clear_active();
        session_runner::set_resume_request(false, false);
    }
}

MARMEL_TEST_MAIN()

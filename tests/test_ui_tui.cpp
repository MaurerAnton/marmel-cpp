// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive unit & integration tests for UI transcript, helpers, raw mode,
// TUI layout/state/formatting/math/composer/keybindings/overlays/TestBackend
// rendering, UI capture/restore round-trip, and headless session execution.

#include "common/mock_http_server.hpp"
#include "common/test_harness.hpp"
#include "common/test_scratch.hpp"

#include <atomic>
#include <memory>
#include <sstream>

#include "marmel/config.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/ui/helpers.hpp"
#include "marmel/ui/raw.hpp"
#include "marmel/ui/session.hpp"
#include "marmel/ui/transcript.hpp"
#include "marmel/ui/tui/backend.hpp"
#include "marmel/ui/tui/formatting.hpp"
#include "marmel/ui/tui/layout.hpp"
#include "marmel/ui/tui/state.hpp"
#include "marmel/ui/tui/tui.hpp"

using namespace marmel;
using namespace marmel::ui;
using namespace marmel::ui::tui;
using namespace marmel::test;

MARMEL_TEST(ui_transcript_roundtrip_and_steering_history) {
    UiTranscript tr;
    tr.append(UiRecord::user("Build JIT"));
    tr.append(UiRecord::assistant("Starting now.", "Let us plan."));
    tr.append(UiRecord::tool_call("glob(src/*.cpp)"));
    tr.append(UiRecord::tool_result("src/main.cpp"));
    tr.append(UiRecord::task_completed("t-001"));
    tr.append(UiRecord::task_failed("t-002", "compile error"));
    tr.append(UiRecord::status("Checkpoint"));

    tr.append(UiRecord::user("How is coder doing?"));
    tr.append(UiRecord::steer_response(
        "\n[Arbitrator]: Forwarded notice notice-1 to coder — awaiting specialist reply.\n"));
    tr.append(UiRecord::steer_response(
        "\n[Arbitrator]: Coder finished and all tests pass.\n"));

    Json j = tr.to_json();
    auto loaded = UiTranscript::from_json(j);
    ASSERT_TRUE(loaded.has_value());
    ASSERT_EQ(*loaded, tr);

    auto hist = tr.extract_steering_history();
    ASSERT_EQ(hist.size(), 1U);
    ASSERT_EQ(hist[0].first, "How is coder doing?");
    ASSERT_EQ(hist[0].second, "Coder finished and all tests pass.");
}

MARMEL_TEST(ui_helpers_abort_gate_and_chunking) {
    // UTF-8 safe chunking never splits a multi-byte sequence
    std::string utf8 = "abc\xE4\xB8\x96\xE7\x95\x8Cxyz";
    auto chunks = chunk_utf8(utf8, 5);
    std::string joined;
    for (auto sv : chunks) joined.append(sv);
    ASSERT_EQ(joined, utf8);

    // Destructive command gate differs between Raw (legacy) and TUI (gated)
    std::ostringstream oss;
    raw::RawRenderer raw_r(&oss);
    auto backend = std::make_unique<TestBackend>(120, 40);
    TuiRenderer tui_r(std::move(backend));

    ASSERT_TRUE(is_abort_for_renderer(raw_r, "stop"));
    ASSERT_FALSE(is_abort_for_renderer(tui_r, "stop")); // TUI treats bare word as normal steering text!
    ASSERT_TRUE(is_abort_for_renderer(tui_r, "/abort"));
    ASSERT_TRUE(is_reset_command("/reset"));
    ASSERT_FALSE(is_reset_command("reset the cache"));

    ASSERT_EQ(classify_llm_error("HTTP 503 Service Unavailable"), "http");
    ASSERT_EQ(classify_llm_error("content_filter triggered"), "content_filter");
    ASSERT_EQ(classify_llm_error("request timeout"), "timeout");
    ASSERT_EQ(classify_llm_error("request timed out"), "unknown");
}

MARMEL_TEST(tui_formatting_math_preserves_shell_and_currency) {
    // Genuine math gets formatted cleanly
    std::string math = format_terminal_math("Euler: $e^{i\\pi} + 1 = 0$ and $\\alpha + \\beta$");
    ASSERT_CONTAINS(math, "\xCF\x80"); // π
    ASSERT_CONTAINS(math, "\xCE\xB1"); // α
    ASSERT_CONTAINS(math, "\xCE\xB2"); // β

    // Shell vars, currency, and inline code MUST NOT be corrupted
    std::string non_math = "Run echo $HOME and pay $5.00 or $10.50 in `$PATH`";
    std::string untouched = format_terminal_math(non_math);
    ASSERT_CONTAINS(untouched, "$HOME");
    ASSERT_CONTAINS(untouched, "$5.00");
    ASSERT_CONTAINS(untouched, "$10.50");
    ASSERT_CONTAINS(untouched, "$PATH");

    // Think tag segment parser
    bool in_think = false;
    auto segs = parse_line_segments("pre <think>secret</think> post", in_think);
    ASSERT_FALSE(in_think);
    ASSERT_EQ(segs.size(), 3U);
    ASSERT_EQ(segs[0].kind, LineSegmentKind::Normal);
    ASSERT_EQ(segs[1].kind, LineSegmentKind::Think);
    ASSERT_EQ(segs[1].text, "secret");
    ASSERT_EQ(segs[2].kind, LineSegmentKind::Normal);

    // Sentence extraction
    std::string buf = "First sentence. Second one! trailing";
    auto sents = extract_complete_sentences(buf);
    ASSERT_EQ(sents.size(), 2U);
    ASSERT_EQ(buf, "trailing");
}

MARMEL_TEST(tui_layout_degradation_ladder_and_modes) {
    UiView view;
    view.mode = ViewMode::Split;
    view.plan_visible = true;
    view.workers_visible = true;
    view.focus = FocusPane::Input;

    // 1. Too small (< 40x10) -> notice only, zero chrome
    auto tiny = compute_layout({0, 0, 30, 8}, view);
    ASSERT_TRUE(tiny.notice.has_value());
    ASSERT_FALSE(tiny.header.has_value());
    ASSERT_FALSE(tiny.transcript.has_value());

    // 2. Wide M4 Split (120x40) -> transcript + plan + workers + header + status + input + footer
    auto wide = compute_layout({0, 0, 120, 40}, view);
    ASSERT_EQ(wide.mode, ViewMode::Split);
    ASSERT_TRUE(wide.header.has_value());
    ASSERT_TRUE(wide.transcript.has_value());
    ASSERT_TRUE(wide.plan.has_value());
    ASSERT_TRUE(wide.workers.has_value());
    ASSERT_TRUE(wide.footer.has_value());
    ASSERT_TRUE(wide.transcript->x < wide.plan->x); // Transcript owns leading left slot!

    // 3. Narrow (< 90 cols) stacks vertically instead of 3-pane horizontal split
    view.focus = FocusPane::Plan;
    auto narrow = compute_layout({0, 0, 80, 30}, view);
    ASSERT_TRUE(narrow.transcript.has_value());
    ASSERT_TRUE(narrow.plan.has_value());
    ASSERT_TRUE(narrow.transcript->y < narrow.plan->y);

    // 4. Short (< 20 rows) drops footer and uses 1-row status bar
    auto short_r = compute_layout({0, 0, 100, 16}, view);
    ASSERT_FALSE(short_r.footer.has_value());
    ASSERT_TRUE(short_r.status.has_value());
    ASSERT_EQ(short_r.status->height, 1U);
}

MARMEL_TEST(tui_renderer_test_backend_modes_composer_overlays_and_session_capture) {
    auto tb = std::make_unique<TestBackend>(120, 40);
    TestBackend* tb_ptr = tb.get();
    TuiRenderer tui(std::move(tb));
    ASSERT_TRUE(tui.init());

    tui.set_plan_content("# Execution Plan\n- [x] t-001: Done step\n- [ ] t-002: Active step\n");
    tui.on_event(Event::message("Hello from Marmel C++20"));
    tui.on_event(Event::status("Running turn 1"));
    SubagentDetail sub;
    sub.name = "coder-t-002";
    sub.task_id = "t-002";
    sub.is_active = true;
    sub.queue = QueueState{1, 2};
    sub.validation_rounds = 1;
    tui.set_subagents({sub});

    // Switch to M4 Split and render frame into TestBackend
    tui.set_view_mode(ViewMode::Split);
    ASSERT_TRUE(tui.force_flush());
    std::string frame = tb_ptr->last_buffer().dump_plain_text();
    ASSERT_CONTAINS(frame, "1/2 done");
    ASSERT_CONTAINS(frame, "Hello from Marmel C++20");
    ASSERT_CONTAINS(frame, "coder-t-002");

    // Composer typing, bracketed paste, undo/redo
    (void)tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::character('h')));
    (void)tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::character('i')));
    (void)tui.handle_terminal_event(TerminalEvent::paste("\nline2"));
    ASSERT_EQ(tui.composer().text(), "hi\nline2");
    ASSERT_TRUE(tui.composer_mut().undo());
    ASSERT_EQ(tui.composer().text(), "hi");
    ASSERT_TRUE(tui.composer_mut().redo());
    ASSERT_EQ(tui.composer().text(), "hi\nline2");

    // Help overlay (?) opened & closed by Esc without arming abort
    (void)tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::F)));
    tui.open_help();
    ASSERT_EQ(tui.overlay(), OverlayState::Help);
    ASSERT_TRUE(tui.force_flush());
    (void)tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::special(KeyCodeKind::Esc)));
    ASSERT_EQ(tui.overlay(), OverlayState::None);
    ASSERT_FALSE(tui.is_abort_armed());

    // Destructive confirm overlay: 'n' cancels, 'y' confirms abort
    tui.show_confirm(ConfirmAction::Abort);
    ASSERT_EQ(tui.overlay(), OverlayState::Confirm);
    (void)tui.handle_terminal_event(TerminalEvent::from_key(KeyEvent::character('n')));
    ASSERT_EQ(tui.overlay(), OverlayState::None);
    ASSERT_FALSE(tui.aborted());

    // Capture -> Restore lossless round-trip
    tui.set_focus(FocusPane::Plan);
    auto captured = tui.capture_ui();
    ASSERT_TRUE(captured.structural_violations().empty());
    ASSERT_EQ(captured.view.focused_panel, "plan");
    ASSERT_EQ(captured.view.view_mode.value_or(""), "split");
    ASSERT_EQ(captured.composer.input_text, "hi\nline2");

    auto tb2 = std::make_unique<TestBackend>(120, 40);
    TuiRenderer tui2(std::move(tb2));
    ASSERT_TRUE(tui2.init());
    tui2.restore_panes(captured);
    ASSERT_EQ(tui2.focus(), FocusPane::Plan);
    ASSERT_EQ(tui2.view_mode(), ViewMode::Split);
    ASSERT_EQ(tui2.composer().text(), "hi\nline2");
    // Restored messages include original messages plus non-adopted token witness warning (upstream invariant)
    ASSERT_TRUE(tui2.messages().size() >= tui.messages().size());
    for (std::size_t i = 0; i < tui.messages().size(); ++i) {
        ASSERT_EQ(tui2.messages()[i], tui.messages()[i]);
    }
    ASSERT_CONTAINS(tui2.messages().back(), "tokens_out witness");
}

MARMEL_TEST(raw_renderer_and_headless_session_loop_e2e) {
    TempDir ws("marmel_session_e2e");
    harness::ScopedWorkspaceRoot ws_guard(ws.path());

    std::atomic<int> reqs{0};
    MockHttpServer srv([&](const HttpRequest&) -> HttpResponse {
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        if (++reqs == 1) {
            r.stream_chunks = {make_sse_tool_call_response(
                "call_1", "glob", R"({"pattern":"*"})")};
        } else {
            r.stream_chunks = {make_sse_chat_response("All workspace checks complete.")};
        }
        return r;
    });

    config::Config cfg;
    cfg.backend_url = srv.v1_url();
    cfg.model = "e2e-model";
    cfg.session_enabled = false;
    config::set_active(cfg);

    std::ostringstream raw_out;
    raw::RawRenderer renderer(&raw_out);
    session_runner::SessionBounds bounds;
    bounds.turn_idle = std::chrono::seconds(10);
    bounds.turn_hard_cap = std::chrono::seconds(30);
    bounds.failure_threshold = 3;

    auto res = session_runner::run_session_with_bounds_report(
        cfg, renderer, std::string("Inspect workspace"), nullptr, bounds);
    ASSERT_TRUE(res.ok);
    ASSERT_FALSE(res.report.turn_cap_reached());
    ASSERT_CONTAINS(raw_out.str(), "All workspace checks complete.");
    ASSERT_CONTAINS(raw_out.str(), "[done]");

    config::clear_active();
}

MARMEL_TEST_MAIN()

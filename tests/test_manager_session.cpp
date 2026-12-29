// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive unit & integration tests for manager (ContextEngine, Plan,
// TurnWatchdog/FailureBudget) and session persistence (FNV-1a fingerprint,
// MessageRecord null-vs-empty preservation, TimePoint, WorkerJournal, atomic
// manifest-last commit, verify-before-parse restore ladder, and 2-pass N0-N6
// normalization).

#include "common/test_harness.hpp"
#include "common/test_scratch.hpp"

#include <chrono>
#include <fstream>
#include <string>
#include <thread>

#include "marmel/harness/fs.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/manager/loop.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/markers.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/session/session.hpp"

using namespace marmel;
using namespace marmel::manager;
using namespace marmel::session;
using namespace marmel::test;

MARMEL_TEST(context_engine_tokens_compaction_pair_repair_and_rebirth) {
    ASSERT_TRUE(count_text_tokens("Hello world, this is a token test!") >= 5U);
    ASSERT_TRUE(is_injected_advisory("(SYSTEM: SESSION RESTORED from bundle)"));
    ASSERT_TRUE(is_injected_advisory("(SYSTEM: CONTEXT BUDGET ADVISORY..."));
    ASSERT_FALSE(is_injected_advisory("User: please implement feature X"));

    // Bidirectional tool_call <-> tool pairing repair
    std::vector<types::Message> broken = {
        types::Message::system("sys"),
        types::Message::user("goal"),
        types::Message::tool("orphan_0", "stale result"),
        types::Message::assistant(std::nullopt, std::nullopt,
                                  {types::ToolCall::make("c1", "read_file", "{}"),
                                   types::ToolCall::make("c2", "glob", "{}")}),
        types::Message::tool("c1", "file body"),
    };
    auto repaired = repair_tool_call_pairs(broken);
    bool found_orphan = false;
    bool found_c2_aborted = false;
    for (const auto& m : repaired) {
        if (m.role == types::MsgRole::Tool) {
            if (m.tool_call_id == "orphan_0") found_orphan = true;
            if (m.tool_call_id == "c2" && m.content.value_or("") == std::string(manager::ABORTED_TOOL_RESULT)) {
                found_c2_aborted = true;
            }
        }
    }
    ASSERT_FALSE(found_orphan);
    ASSERT_TRUE(found_c2_aborted);

    // 80% rebirth advisory + 90%->70% compaction + perform_rebirth
    ContextEngine ctx(500);
    ctx.set_system_prompt("You are Manager.");
    ctx.set_goal("Finish porting.");
    for (int i = 0; i < 30; ++i) {
        ctx.push(types::Message::user("Long turn payload number " + std::to_string(i) +
                                      " with lots of words to consume context budget reliably."));
        ctx.push(types::Message::assistant("Acknowledged turn " + std::to_string(i) +
                                           " with detailed summary and progress notes."));
    }
    ASSERT_TRUE(ctx.should_compact());
    auto comp = ctx.compact_if_needed();
    ASSERT_EQ(comp.kind, CompactionOutcomeKind::Compacted);
    ASSERT_TRUE(comp.after_tokens < comp.before_tokens);
    ASSERT_EQ(ctx.messages()[0].role, types::MsgRole::System);
    ASSERT_EQ(ctx.messages()[1].role, types::MsgRole::User);

    ctx.perform_rebirth("Completed steps 1-4; next edit src/main.cpp line 42.");
    ASSERT_TRUE(ctx.messages().size() <= 5U);
    ASSERT_EQ(ctx.messages()[0].content.value_or(""), "You are Manager.");
    ASSERT_EQ(ctx.messages()[1].content.value_or(""), "Finish porting.");
}

MARMEL_TEST(plan_deliverable_gated_check_off_archive_and_cleanup) {
    TempDir tmp("marmel_plan_test");
    Plan plan = Plan::at(tmp.path() / ".marmel");

    ASSERT_FALSE(plan.exists());
    ASSERT_EQ(plan.work_state().kind, PlanWorkStateKind::NoPlan);

    ASSERT_TRUE(plan.create("# Execution Plan\n- [ ] t-001: Step A\n- [ ] t-002: Step B\n"));
    ASSERT_TRUE(plan.exists());
    ASSERT_EQ(plan.pending_tasks().size(), 2U);

    // Failed marker MUST NOT check off task
    auto failed_m = markers::MissionMarker::make_failed("build error");
    ASSERT_FALSE(plan.check_plan_on_deliverable(failed_m, "FAILED: build error", "t-001"));
    ASSERT_EQ(plan.pending_tasks().size(), 2U);

    // Complete marker checks off t-001 then t-002
    auto ok1 = markers::MissionMarker::make_complete("t-001");
    ASSERT_TRUE(plan.check_plan_on_deliverable(ok1, "MISSION COMPLETE [t-001]", "t-001"));
    ASSERT_EQ(plan.pending_tasks().size(), 1U);

    auto ok2 = markers::MissionMarker::make_complete("t-002");
    ASSERT_TRUE(plan.check_plan_on_deliverable(ok2, "MISSION COMPLETE [t-002]", "t-002"));
    ASSERT_TRUE(plan.is_complete());

    // Archive completed plan
    auto archived = plan.archive();
    ASSERT_TRUE(archived.has_value());
    ASSERT_TRUE(std::filesystem::exists(*archived));
    ASSERT_TRUE(std::filesystem::exists(plan.latest_archive_path()));

    // User-authored file must survive cleanup_completed
    ASSERT_TRUE(harness::fs::write_file_atomic(plan.dir() / "marmel.toml", "model = \"keep\"\n"));
    manager::set_keep_session(false);
    (void)plan.cleanup_completed();
    ASSERT_TRUE(std::filesystem::exists(plan.dir() / "marmel.toml"));
}

MARMEL_TEST(session_fnv1a_message_record_and_timepoint_invariants) {
    // Standard FNV-1a 64-bit vectors
    ASSERT_EQ(fingerprint(""), 0xcbf29ce484222325ULL);
    ASSERT_EQ(fingerprint("a"), 0xaf63dc4c8601ec8cULL);
    ASSERT_EQ(fingerprint("foobar"), 0x85944171f73967e8ULL);

    // MessageRecord preserves Assistant content == nullopt vs Some("") losslessly
    auto wire_null = types::Message::assistant(std::nullopt, "thoughts",
                                               {types::ToolCall::make("c1", "run_command", "{ broken")});
    auto wire_empty = types::Message::assistant(std::string(""), std::nullopt, {});

    auto rec_null = MessageRecord::from_wire(wire_null);
    auto rec_empty = MessageRecord::from_wire(wire_empty);

    Json j_null = to_json(rec_null);
    Json j_empty = to_json(rec_empty);
    ASSERT_TRUE(j_null["content"].is_null());
    ASSERT_TRUE(j_empty["content"].is_string());
    ASSERT_EQ(j_empty["content"].as_string(), "");

    auto rt_null = message_record_from_json_strict(j_null);
    auto rt_empty = message_record_from_json_strict(j_empty);
    ASSERT_TRUE(rt_null.has_value() && !rt_null->content.has_value());
    ASSERT_TRUE(rt_empty.has_value() && rt_empty->content.has_value() && rt_empty->content->empty());
    // Opaque malformed arguments survive verbatim without rewriting
    ASSERT_EQ(rt_null->tool_calls[0].function.arguments, "{ broken");
    ASSERT_TRUE(rt_null->tool_calls[0].is_malformed());

    // Strict deny_unknown_fields on MessageRecord
    std::string err;
    ASSERT_FALSE(message_record_from_json_strict(
        Json::parse(R"({"role":"user","content":"hi","unknown_future":1})"), &err).has_value());

    // TimePoint sanity & future-clock clamping
    auto tp = TimePoint::now();
    ASSERT_TRUE(tp.is_sane());
    ASSERT_TRUE(tp.elapsed_secs >= 0.0);
    TimePoint bad_tp{-1.0, tp.wall};
    ASSERT_FALSE(bad_tp.is_sane());
}

MARMEL_TEST(session_commit_restore_corruption_and_partial_worker_tolerance) {
    TempDir tmp("marmel_session_bundle");
    Plan plan = Plan::at(tmp.path() / ".marmel");
    auto bundle = bundle_dir(plan);
    reset_commit_cache_for_test();

    // L0: NoBundle + legacy journal detection
    std::filesystem::create_directories(plan.dir());
    ASSERT_TRUE(harness::fs::write_file_atomic(plan.dir() / ".session_transcript.json", "[]"));
    auto empty_out = load_bundle(bundle);
    ASSERT_EQ(empty_out.kind, RestoreOutcomeKind::NoBundle);
    ASSERT_EQ(empty_out.legacy_journals.size(), 1U);

    // Build a realistic bundle with Manager (including a dangling tool call!), UI, and 2 workers
    ContextEngine ctx(16384);
    ctx.set_system_prompt("PINNED SYSTEM PROMPT");
    ctx.set_goal("PINNED USER GOAL");
    ctx.push(types::Message::assistant(std::nullopt, "thinking",
                                       {types::ToolCall::make("call_dangling", "read_file", R"({"path":"a.cpp"})")}));

    CapturePayload payload;
    payload.manager = capture_manager_section(ctx);
    UiSection ui;
    ui.chat_messages = {"User: PINNED USER GOAL", "Assistant: working..."};
    ui.status_line = "Running";
    ui.view.focused_panel = "input";
    ui.view.view_mode = "split";
    ui.view.follow = true;
    payload.ui = ui;

    auto make_worker = [&](std::string key, std::uint64_t seq_val) {
        WorkerSection w;
        w.worker_key = std::move(key);
        w.worker_id_seq_value = seq_val;
        w.role = agents::Agent::Coder;
        w.status = WorkerStatus::InProgress;
        w.status_label = "In Progress";
        w.started = TimePoint::now();
        w.brief = "Implement feature";
        w.history_source = HistorySource::LiveMirror;
        w.history = {
            MessageRecord::from_wire(types::Message::system("coder sys")),
            MessageRecord::from_wire(types::Message::user("do task")),
        };
        w.dangling = DanglingToolCallState::observe(w.history);
        return w;
    };
    payload.workers = {make_worker("coder-t-001", 10), make_worker("coder-t-001#2", 11)};
    payload.identity_floors = IdentityFloors{20, 5, 10};

    CommitPolicy policy;
    CommitLock lock;
    auto wr = write_bundle(bundle, "sess-100", payload, ProcessEnding::in_progress(), policy, lock);
    ASSERT_TRUE(wr.is_ok());
    ASSERT_EQ(wr.report->members_written.size(), 4U); // 2 workers + ui + manager

    // Second commit with same payload updates saved timestamps cleanly without creating orphans
    auto wr2 = write_bundle(bundle, "sess-100", payload, ProcessEnding::in_progress(), policy, lock);
    ASSERT_TRUE(wr2.is_ok());
    ASSERT_EQ(wr2.report->orphans_removed, 0U);
    ASSERT_EQ(wr2.report->members_written.size() + wr2.report->members_skipped_identical, 4U);

    // Full restore succeeds, infers HardKillInferred, heals dangling call in 2 stable passes!
    auto restored = load_bundle(bundle);
    ASSERT_EQ(restored.kind, RestoreOutcomeKind::Restored);
    ASSERT_EQ(restored.ending.kind, ProcessEndingKind::HardKillInferred);
    ASSERT_TRUE(restored.report.pins_verified);
    ASSERT_EQ(restored.report.normalization_passes, 2);
    ASSERT_TRUE(restored.report.normalization_stable);
    ASSERT_EQ(restored.report.aborted_results_synthesized, 1U);
    ASSERT_EQ(restored.session->workers.size(), 2U);

    // Install restored workers -> raises floors and marks interrupted
    orchestrator::clear_all_workers_for_test();
    auto wrep = install_restored_workers(restored.session->workers, restored.session->identity_floors);
    ASSERT_EQ(wrep.interrupted.size(), 2U);
    ASSERT_TRUE(orchestrator::worker_id_floor() >= 20U);
    std::string notice_txt = restore_notice(wrep, restored.ending);
    ASSERT_CONTAINS(notice_txt, std::string(SESSION_RESTORE_NOTICE_PREFIX));
    ASSERT_CONTAINS(notice_txt, std::string(INTERRUPTED_STATUS_LABEL));

    // Corrupt ONE worker file -> PartiallyRestored (single corrupt worker tolerated)
    auto w1_path = worker_path(bundle, "coder-t-001");
    ASSERT_TRUE(harness::fs::write_file_atomic(w1_path, "CORRUPTED BYTES"));
    auto partial = load_bundle(bundle);
    ASSERT_EQ(partial.kind, RestoreOutcomeKind::PartiallyRestored);
    ASSERT_EQ(partial.unrecoverable_workers.size(), 1U);
    ASSERT_EQ(partial.unrecoverable_workers[0], "coder-t-001");

    // Corrupt SECOND worker file -> Refused (fail-closed!)
    auto w2_path = worker_path(bundle, "coder-t-001#2");
    ASSERT_TRUE(harness::fs::write_file_atomic(w2_path, "ALSO CORRUPTED"));
    auto refused = load_bundle(bundle);
    ASSERT_EQ(refused.kind, RestoreOutcomeKind::Refused);
    ASSERT_TRUE(refused.refusal.has_value());
    ASSERT_CONTAINS(refused.refusal->display(bundle), "was NOT modified");

    // Corrupt manager.json -> Refused (ByteLen or Fingerprint)
    ASSERT_TRUE(harness::fs::write_file_atomic(manager_path(bundle), "TAMPERED"));
    auto refused_mgr = load_bundle(bundle);
    ASSERT_EQ(refused_mgr.kind, RestoreOutcomeKind::Refused);
    ASSERT_TRUE(refused_mgr.refusal->code == RefusalCode::ByteLen ||
                refused_mgr.refusal->code == RefusalCode::Fingerprint);

    orchestrator::clear_all_workers_for_test();
}

MARMEL_TEST(loop_watchdog_and_failure_budget) {
    FailureBudget fb(3);
    ASSERT_EQ(fb.record_failure("t-1"), FailureVerdict::Retry);
    ASSERT_EQ(fb.record_failure("t-1"), FailureVerdict::Retry);
    ASSERT_EQ(fb.record_failure("t-1"), FailureVerdict::Escalate);
    ASSERT_EQ(fb.record_failure("t-1"), FailureVerdict::Refuse);
    fb.reset("t-1");
    ASSERT_EQ(fb.record_failure("t-1"), FailureVerdict::Retry);

    TurnWatchdog wd(std::chrono::milliseconds(30), std::chrono::milliseconds(200));
    ASSERT_FALSE(wd.expired().has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(45));
    auto exp = wd.expired();
    ASSERT_TRUE(exp.has_value());
    ASSERT_EQ(*exp, DeadlineKind::Stalled);
    wd.touch();
    ASSERT_FALSE(wd.expired().has_value());
}

MARMEL_TEST_MAIN()

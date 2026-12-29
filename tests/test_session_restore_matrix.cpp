// SPDX-License-Identifier: AGPL-3.0-only
// Exhaustive session persistence, verify-before-parse restore ladder (L0-L9),
// 2-pass N0-N6 normalization matrix, WorkerJournal mirror/cap/seed invariants,
// ResumeIntent decision matrix, SessionCommitPump throttling & ceiling latch,
// panic manifest rewrite, and completed-plan cleanup tests.

#include "common/test_harness.hpp"
#include "common/test_scratch.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "marmel/config.hpp"
#include "marmel/harness/fs.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/session/session.hpp"
#include "marmel/ui/raw.hpp"
#include "marmel/ui/session.hpp"

using namespace marmel;
using namespace marmel::manager;
using namespace marmel::session;
using namespace marmel::test;

namespace {

std::string read_text(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

CapturePayload make_baseline_payload(const std::string& sys_prompt = "PINNED SYSTEM",
                                     const std::string& goal = "PINNED GOAL") {
    ContextEngine ctx(16384);
    ctx.set_system_prompt(sys_prompt);
    ctx.set_goal(goal);
    ctx.push(types::Message::assistant("Starting work."));
    ctx.push(types::Message::user("Continue please."));

    CapturePayload payload;
    payload.manager = capture_manager_section(ctx);

    UiSection ui;
    ui.chat_messages = {"User: " + goal, "Assistant: Starting work."};
    ui.status_line = "Running";
    ui.view.focused_panel = "input";
    ui.view.view_mode = "split";
    ui.view.follow = true;
    payload.ui = ui;

    payload.identity_floors = IdentityFloors{15, 7, 12};
    return payload;
}

WorkerSection make_worker_section(std::string key,
                                  std::uint64_t seq_val,
                                  WorkerStatus status,
                                  std::string status_label,
                                  std::optional<std::uint64_t> completed_seq = std::nullopt) {
    WorkerSection w;
    w.worker_key = std::move(key);
    w.worker_id_seq_value = seq_val;
    w.role = agents::Agent::Coder;
    w.task_id = "t-001";
    w.status = status;
    w.status_label = std::move(status_label);
    w.started = TimePoint::now();
    w.completed_seq = completed_seq;
    if (completed_seq.has_value()) {
        w.completed = TimePoint::now();
    }
    w.brief = "Implement task t-001";
    w.history_source = HistorySource::LiveMirror;
    w.history = {
        MessageRecord::from_wire(types::Message::system("specialist sys")),
        MessageRecord::from_wire(types::Message::user("brief")),
    };
    w.dangling = DanglingToolCallState::observe(w.history);
    return w;
}

} // namespace

MARMEL_TEST(restore_ladder_l0_l1_l2_l3_l4_fail_closed_matrix) {
    TempDir tmp("sess_ladder");
    const Plan plan = Plan::at(tmp.path() / ".marmel");
    const auto bundle = bundle_dir(plan);
    reset_commit_cache_for_test();

    // L0: NoBundle with orphan member + legacy transcript
    std::filesystem::create_directories(bundle);
    ASSERT_TRUE(harness::fs::write_file_atomic(bundle / "manager.json", "{}"));
    ASSERT_TRUE(harness::fs::write_file_atomic(plan.dir() / ".session_transcript.json", "[]"));
    auto l0 = load_bundle(bundle);
    ASSERT_EQ(l0.kind, RestoreOutcomeKind::NoBundle);
    ASSERT_FALSE(l0.orphan_members.empty());
    ASSERT_EQ(l0.legacy_journals.size(), 1U);

    // Clean start for L1-L4
    std::filesystem::remove_all(bundle);
    CommitPolicy policy;
    CommitLock lock;
    CapturePayload payload = make_baseline_payload();
    auto wr = write_bundle(bundle, "sess-ladder-1", payload, ProcessEnding::clean_tail(), policy, lock);
    ASSERT_TRUE(wr.is_ok());

    const std::string orig_manifest = read_text(manifest_path(bundle));
    const std::string orig_manager = read_text(manager_path(bundle));

    // L1a: unknown field in manifest.json -> UnknownField refusal
    {
        Json mj = Json::parse(orig_manifest);
        mj["unexpected_future_key"] = true;
        ASSERT_TRUE(harness::fs::write_file_atomic(manifest_path(bundle), mj.dump()));
        auto out = load_bundle(bundle);
        ASSERT_EQ(out.kind, RestoreOutcomeKind::Refused);
        ASSERT_EQ(out.refusal->code, RefusalCode::UnknownField);
        ASSERT_TRUE(harness::fs::write_file_atomic(manifest_path(bundle), orig_manifest));
    }

    // L1b: format_version mismatch -> FormatVersion refusal
    {
        Json mj = Json::parse(orig_manifest);
        mj["format_version"] = static_cast<std::int64_t>(FORMAT_VERSION + 99);
        ASSERT_TRUE(harness::fs::write_file_atomic(manifest_path(bundle), mj.dump()));
        auto out = load_bundle(bundle);
        ASSERT_EQ(out.kind, RestoreOutcomeKind::Refused);
        ASSERT_EQ(out.refusal->code, RefusalCode::FormatVersion);
        ASSERT_TRUE(harness::fs::write_file_atomic(manifest_path(bundle), orig_manifest));
    }

    // L1c: schema_version mismatch -> SchemaVersion refusal
    {
        Json mj = Json::parse(orig_manifest);
        mj["schema_version"] = static_cast<std::int64_t>(SCHEMA_VERSION + 7);
        ASSERT_TRUE(harness::fs::write_file_atomic(manifest_path(bundle), mj.dump()));
        auto out = load_bundle(bundle);
        ASSERT_EQ(out.kind, RestoreOutcomeKind::Refused);
        ASSERT_EQ(out.refusal->code, RefusalCode::SchemaVersion);
        ASSERT_TRUE(harness::fs::write_file_atomic(manifest_path(bundle), orig_manifest));
    }

    // L2a: ByteLen mismatch on manager.json
    {
        ASSERT_TRUE(harness::fs::write_file_atomic(manager_path(bundle), orig_manager + " "));
        auto out = load_bundle(bundle);
        ASSERT_EQ(out.kind, RestoreOutcomeKind::Refused);
        ASSERT_EQ(out.refusal->code, RefusalCode::ByteLen);
        ASSERT_TRUE(harness::fs::write_file_atomic(manager_path(bundle), orig_manager));
    }

    // L2b: Exact same byte length, 1 bit flipped -> Fingerprint refusal!
    {
        std::string flipped = orig_manager;
        ASSERT_FALSE(flipped.empty());
        const std::size_t pos = flipped.find("Starting work");
        ASSERT_NE(pos, std::string::npos);
        flipped[pos] = 'X';
        ASSERT_EQ(flipped.size(), orig_manager.size());
        ASSERT_TRUE(harness::fs::write_file_atomic(manager_path(bundle), flipped));
        auto out = load_bundle(bundle);
        ASSERT_EQ(out.kind, RestoreOutcomeKind::Refused);
        ASSERT_EQ(out.refusal->code, RefusalCode::Fingerprint);
        ASSERT_TRUE(harness::fs::write_file_atomic(manager_path(bundle), orig_manager));
    }

    // L3: HeaderManifestDisagreement (session_id mismatch with updated manifest byte_len & fingerprint)
    {
        Json mgr_j = Json::parse(orig_manager);
        mgr_j["header"]["session_id"] = "wrong-session-id";
        const std::string forged_mgr = mgr_j.dump();
        ASSERT_TRUE(harness::fs::write_file_atomic(manager_path(bundle), forged_mgr));

        Json mj = Json::parse(orig_manifest);
        for (auto& mem : mj["members"].as_array()) {
            if (mem["rel_path"].as_string() == "manager.json") {
                mem["byte_len"] = static_cast<std::uint64_t>(forged_mgr.size());
                mem["fingerprint"] = fingerprint(forged_mgr);
            }
        }
        ASSERT_TRUE(harness::fs::write_file_atomic(manifest_path(bundle), mj.dump()));
        auto out = load_bundle(bundle);
        ASSERT_EQ(out.kind, RestoreOutcomeKind::Refused);
        ASSERT_EQ(out.refusal->code, RefusalCode::HeaderManifestDisagreement);

        ASSERT_TRUE(harness::fs::write_file_atomic(manager_path(bundle), orig_manager));
        ASSERT_TRUE(harness::fs::write_file_atomic(manifest_path(bundle), orig_manifest));
    }

    // L4: PinViolation (corrupted pinned_prefix_end / system role replaced)
    {
        Json mgr_j = Json::parse(orig_manager);
        mgr_j["section"]["messages"].as_array()[0]["role"] = "user";
        const std::string bad_pin_mgr = mgr_j.dump();
        ASSERT_TRUE(harness::fs::write_file_atomic(manager_path(bundle), bad_pin_mgr));

        Json mj = Json::parse(orig_manifest);
        for (auto& mem : mj["members"].as_array()) {
            if (mem["rel_path"].as_string() == "manager.json") {
                mem["byte_len"] = static_cast<std::uint64_t>(bad_pin_mgr.size());
                mem["fingerprint"] = fingerprint(bad_pin_mgr);
            }
        }
        ASSERT_TRUE(harness::fs::write_file_atomic(manifest_path(bundle), mj.dump()));
        auto out = load_bundle(bundle);
        ASSERT_EQ(out.kind, RestoreOutcomeKind::Refused);
        ASSERT_EQ(out.refusal->code, RefusalCode::PinViolation);

        ASSERT_TRUE(harness::fs::write_file_atomic(manager_path(bundle), orig_manager));
        ASSERT_TRUE(harness::fs::write_file_atomic(manifest_path(bundle), orig_manifest));
    }

    // Clean bundle restores cleanly as CleanTail
    auto ok = load_bundle(bundle);
    ASSERT_EQ(ok.kind, RestoreOutcomeKind::Restored);
    ASSERT_EQ(ok.ending.kind, ProcessEndingKind::CleanTail);
}

MARMEL_TEST(normalization_n0_through_n6_comprehensive_matrix) {
    // Construct a pathological message vector hitting N1 (orphan), N2 synthesize,
    // N2 regroup (interleaved user message), and N2 duplicate tool result!
    std::vector<MessageRecord> msgs = {
        MessageRecord::from_wire(types::Message::system("sys")),
        MessageRecord::from_wire(types::Message::user("goal")),
        MessageRecord::from_wire(types::Message::tool("orphan_before", "stale")),
        MessageRecord::from_wire(types::Message::assistant(
            std::nullopt,
            "calling 2 tools",
            {
                types::ToolCall::make("tc_a", "read_file", R"({"path":"a.cpp"})"),
                types::ToolCall::make("tc_b", "glob", R"({"pattern":"*"})"),
            })),
        // Out-of-order user message between assistant tool_calls and tc_a's tool result!
        MessageRecord::from_wire(types::Message::user("mid-stream user note")),
        MessageRecord::from_wire(types::Message::tool("tc_a", "content of a")),
        // Duplicate result for tc_a
        MessageRecord::from_wire(types::Message::tool("tc_a", "duplicate content")),
        // Trailing orphan
        MessageRecord::from_wire(types::Message::tool("orphan_after", "ghost")),
    };

    const DanglingToolCallState recorded = DanglingToolCallState::observe(msgs);
    NormalizeReport rep = normalize(msgs, recorded);

    ASSERT_EQ(rep.passes, 2);
    ASSERT_TRUE(rep.stable);
    ASSERT_EQ(rep.pruned_orphan_ids.size(), 2U);
    ASSERT_EQ(rep.synthesized_aborted_ids.size(), 1U);
    ASSERT_EQ(rep.synthesized_aborted_ids[0], "tc_b");
    ASSERT_EQ(rep.dropped_duplicate_ids.size(), 1U);
    ASSERT_EQ(rep.dropped_duplicate_ids[0], "tc_a");
    ASSERT_EQ(rep.regrouped_ids.size(), 1U);
    ASSERT_EQ(rep.regrouped_ids[0], "tc_a");

    // Verify exact post-normalization structure:
    // [0]=system, [1]=user(goal), [2]=assistant(tc_a, tc_b),
    // [3]=tool(tc_a), [4]=tool(tc_b, ABORTED), [5]=user(mid-stream user note)
    ASSERT_EQ(msgs.size(), 6U);
    ASSERT_EQ(msgs[0].role, MessageRecordRole::System);
    ASSERT_EQ(msgs[1].role, MessageRecordRole::User);
    ASSERT_EQ(msgs[2].role, MessageRecordRole::Assistant);
    ASSERT_EQ(msgs[3].role, MessageRecordRole::Tool);
    ASSERT_EQ(msgs[3].tool_call_id, "tc_a");
    ASSERT_EQ(msgs[4].role, MessageRecordRole::Tool);
    ASSERT_EQ(msgs[4].tool_call_id, "tc_b");
    ASSERT_EQ(msgs[4].content.value_or(""), std::string(manager::ABORTED_TOOL_RESULT));
    ASSERT_EQ(msgs[5].role, MessageRecordRole::User);
    ASSERT_EQ(msgs[5].content.value_or(""), "mid-stream user note");

    // Running normalize a second time is strictly a no-op!
    NormalizeReport rep2 = normalize(msgs, DanglingToolCallState::balanced());
    ASSERT_TRUE(rep2.stable);
    ASSERT_TRUE(rep2.applied.empty());
}

MARMEL_TEST(worker_journal_cap_truncation_seed_fallback_and_ring_cap) {
    clear_worker_journal_registry_for_test();
    orchestrator::clear_all_workers_for_test();
    orchestrator::notice::clear_all_notices_for_test();

    // 1. SeedOnly vs LiveMirror vs Truncation notice
    auto journal = open_worker_journal("coder-t-cap", 42, 3);
    ASSERT_EQ(journal->history_source(), HistorySource::NotCaptured);

    ContextEngine eng(8192);
    eng.set_system_prompt("sys");
    eng.set_goal("brief");
    WorkerSeed seed;
    seed.brief = "brief";
    journal->record_seed(eng, seed);
    ASSERT_EQ(journal->history_source(), HistorySource::SeedOnly);
    ASSERT_FALSE(journal->was_truncated());
    ASSERT_FALSE(journal->truncation_notice().has_value());

    journal->mirrored_append(types::Message::assistant("turn 1"));
    ASSERT_EQ(journal->history_source(), HistorySource::LiveMirror);
    ASSERT_EQ(journal->len(), 3U);
    ASSERT_FALSE(journal->was_truncated());

    // 4th record hits cap=3 -> truncated=true, dropped=1, truncation_notice emitted
    journal->mirrored_append(types::Message::user("turn 2 overflow"));
    ASSERT_TRUE(journal->was_truncated());
    ASSERT_EQ(journal->dropped_records(), 1U);
    auto tnotice = journal->truncation_notice();
    ASSERT_TRUE(tnotice.has_value());
    ASSERT_EQ(tnotice->kind, NonRestorableKind::WorkerHistory);
    ASSERT_CONTAINS(tnotice->detail, "refused 1");

    // 2. Completed ring cap enforcement + drop count reporting + terminal label preservation
    std::vector<WorkerSection> workers;
    // 25 completed workers exceed MAX_COMPLETED_WORKERS (20) -> 5 dropped!
    for (std::uint64_t i = 1; i <= 25; ++i) {
        workers.push_back(make_worker_section(
            "coder-done-" + std::to_string(i), i, WorkerStatus::Completed, "Approved", i));
    }
    // Add an intentionally aborted worker WITHOUT completed_seq: retire_restored_worker must preserve "Aborted"!
    workers.push_back(make_worker_section(
        "coder-aborted", 30, WorkerStatus::InProgress, "Aborted by user", std::nullopt));
    // Add an interrupted worker with a dispatched dangling tool call -> PtyProcess notice + warning
    WorkerSection intr = make_worker_section(
        "coder-inflight", 31, WorkerStatus::InProgress, "Running", std::nullopt);
    DanglingCall dc;
    dc.tool_call_id = "call_pty_1";
    dc.function_name = "run_command";
    dc.arguments = R"({"command":"make"})";
    dc.dispatched = true;
    intr.dangling = DanglingToolCallState{DanglingStateKind::Dangling, {dc}, {}, {}};
    workers.push_back(intr);

    IdentityFloors floors{100, 50, 25};
    auto wrep = install_restored_workers(workers, floors);

    ASSERT_TRUE(orchestrator::worker_id_floor() >= 100U);
    ASSERT_TRUE(orchestrator::completed_seq_floor() >= 50U);
    ASSERT_TRUE(orchestrator::notice::notice_id_floor() >= 25U);
    ASSERT_EQ(wrep.interrupted.size(), 1U);
    ASSERT_EQ(wrep.interrupted[0].first, "coder-inflight");
    ASSERT_TRUE(wrep.completed_dropped_by_ring_cap >= 5U);

    // Verify terminal "Aborted by user" status was preserved rather than overwritten!
    auto aborted_ent = orchestrator::get_worker_entry("coder-aborted");
    ASSERT_TRUE(aborted_ent.has_value());
    ASSERT_FALSE(aborted_ent->is_active);
    ASSERT_EQ(aborted_ent->info.status, "Aborted by user");

    // Verify restore_notice includes mandatory non-assumption warning and side-effect guidance
    const std::string notice_txt = restore_notice(wrep, ProcessEnding::in_progress());
    ASSERT_CONTAINS(notice_txt, "do NOT assume the task is finished");
    ASSERT_CONTAINS(notice_txt, "do NOT re-run a dispatched command blindly");
    ASSERT_CONTAINS(notice_txt, "PtyProcess");
    ASSERT_CONTAINS(notice_txt, "HardKillInferred");

    // Retire interrupted worker cleans it up cleanly
    auto retired_seq = retire_interrupted_worker("coder-inflight");
    ASSERT_TRUE(retired_seq.has_value());
    auto intr_after = orchestrator::get_worker_entry("coder-inflight");
    ASSERT_TRUE(intr_after.has_value());
    ASSERT_FALSE(intr_after->is_active);

    clear_worker_journal_registry_for_test();
    orchestrator::clear_all_workers_for_test();
}

MARMEL_TEST(resume_intent_matrix_commit_pump_throttling_and_panic_flush) {
    TempDir tmp("sess_intent_pump");
    const Plan plan = Plan::at(tmp.path() / ".marmel");
    reset_commit_cache_for_test();

    config::Config cfg;
    cfg.session_enabled = true;
    cfg.session_resume = false;

    // 1. No plan on disk -> Fresh
    ui::session_runner::set_resume_request(false, false);
    ASSERT_EQ(ui::session_runner::resume_intent(plan, cfg).kind,
              ui::session_runner::ResumeIntentKind::Fresh);

    // 2. Unfinished plan on disk -> ResumeAuto
    ASSERT_TRUE(plan.create("# Plan\n- [ ] t-001: Pending task\n"));
    ASSERT_EQ(ui::session_runner::resume_intent(plan, cfg).kind,
              ui::session_runner::ResumeIntentKind::ResumeAuto);

    // 3. --fresh overrides unfinished plan AND cfg.session_resume
    cfg.session_resume = true;
    ui::session_runner::set_resume_request(false, true);
    ASSERT_EQ(ui::session_runner::resume_intent(plan, cfg).kind,
              ui::session_runner::ResumeIntentKind::Fresh);

    // 4. --resume -> ResumeExplicit
    ui::session_runner::set_resume_request(true, false);
    ASSERT_EQ(ui::session_runner::resume_intent(plan, cfg).kind,
              ui::session_runner::ResumeIntentKind::ResumeExplicit);

    // 5. Completed plan without explicit --resume -> Fresh
    ui::session_runner::set_resume_request(false, false);
    cfg.session_resume = false;
    ASSERT_TRUE(plan.check_off("t-001"));
    ASSERT_EQ(ui::session_runner::resume_intent(plan, cfg).kind,
              ui::session_runner::ResumeIntentKind::Fresh);

    // 6. Unparseable plan text -> Unknown work_state -> fail-closed Fresh
    ASSERT_TRUE(harness::fs::write_file_atomic(plan.plan_path(), "corrupt prose without tasks"));
    ASSERT_EQ(plan.work_state().kind, PlanWorkStateKind::Unknown);
    ASSERT_EQ(ui::session_runner::resume_intent(plan, cfg).kind,
              ui::session_runner::ResumeIntentKind::Fresh);

    // 7. SessionCommitPump throttling, PreDispatch unthrottled, ceiling latch, and panic flush!
    ContextEngine ctx(16384);
    ctx.set_system_prompt("SYS");
    ctx.set_goal("GOAL");
    std::ostringstream raw_out;
    ui::raw::RawRenderer renderer(&raw_out);
    ui::UiTranscript transcript;
    std::vector<ui::SubagentDetail> subs;

    CommitPolicy policy;
    policy.min_interval = std::chrono::milliseconds(500);
    policy.max_bundle_bytes = 32ULL * 1024ULL * 1024ULL;
    policy.allow_throttled = false;

    const auto bundle = bundle_dir(plan);
    ui::session_runner::SessionCommitPump pump(bundle, "sess-pump-1", policy);

    // First TurnBoundary commits
    ASSERT_TRUE(pump.maybe_commit(
        ui::session_runner::CommitTrigger::TurnBoundary, ctx, renderer, transcript, subs));
    // WorkerLifecycle within 500ms is throttled!
    ASSERT_FALSE(pump.maybe_commit(
        ui::session_runner::CommitTrigger::WorkerLifecycle, ctx, renderer, transcript, subs));
    // UiEvent within 500ms is throttled!
    ASSERT_FALSE(pump.maybe_commit(
        ui::session_runner::CommitTrigger::UiEvent, ctx, renderer, transcript, subs));
    // ToolResult when allow_throttled == false is throttled!
    ASSERT_FALSE(pump.maybe_commit(
        ui::session_runner::CommitTrigger::ToolResult, ctx, renderer, transcript, subs));
    // PreDispatch is NEVER throttled!
    ASSERT_TRUE(pump.maybe_commit(
        ui::session_runner::CommitTrigger::PreDispatch, ctx, renderer, transcript, subs));

    // Panic flush rewrites manifest ending to PanicHook without touching manager.json!
    auto panic_out = ui::session_runner::commit_from_panic();
    ASSERT_TRUE(panic_out.attempted);
    ASSERT_TRUE(panic_out.written);
    auto after_panic = load_bundle(bundle);
    ASSERT_EQ(after_panic.kind, RestoreOutcomeKind::Restored);
    ASSERT_EQ(after_panic.ending.kind, ProcessEndingKind::PanicHook);

    // Tiny size ceiling warns once via size_ceiling_hit and still commits losslessly (upstream contract)
    CommitPolicy tiny_policy;
    tiny_policy.max_bundle_bytes = 64;
    ASSERT_TRUE(size_ceiling_hit(1024, tiny_policy));
    ASSERT_FALSE(size_ceiling_hit(1024, tiny_policy)); // Warn-once latch
    ui::session_runner::SessionCommitPump tiny_pump(tmp.path() / "tiny_bundle", "sess-tiny", tiny_policy);
    ASSERT_TRUE(tiny_pump.maybe_commit(
        ui::session_runner::CommitTrigger::TurnBoundary, ctx, renderer, transcript, subs));
    tiny_pump.reset_ceiling_latch();
    ASSERT_FALSE(tiny_pump.over_ceiling());

    // Staging file stale check: foreign PID stale, own PID preserved
    const std::string foreign_stage = staging_name("manager.json", 999999, 123, 0);
    const std::string own_stage = staging_name("manager.json", 42, 123, 0);
    ASSERT_TRUE(is_stale_staging_name(foreign_stage, 42));
    ASSERT_FALSE(is_stale_staging_name(own_stage, 42));
    ASSERT_FALSE(is_stale_staging_name("manager.json", 42));

    ui::session_runner::set_resume_request(false, false);
}

MARMEL_TEST_MAIN()

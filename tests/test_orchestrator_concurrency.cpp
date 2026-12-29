// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive concurrency & orchestrator integration tests:
// multi-threaded pool FIFO stress & high-water enforcement, queued cancellation,
// CallClass reserve slots, preemption ACK-timeout non-cancellation invariant +
// explicit abort_matching, dual-filter cancel_active_worker AND semantics,
// completed ring cap eviction count, notice capacity overflow & arbitrator
// reply evaluation over MockHttpServer, and steer bridge sleep-budget/drain safety.

#include "common/mock_http_server.hpp"
#include "common/test_harness.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "marmel/config.hpp"
#include "marmel/llm/client.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/pool.hpp"
#include "marmel/orchestrator/preemption.hpp"
#include "marmel/orchestrator/steer.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/ui/bridge.hpp"
#include "marmel/ui/raw.hpp"

using namespace marmel;
using namespace marmel::orchestrator;
using namespace marmel::test;

MARMEL_TEST(pool_multithreaded_stress_high_water_and_queued_cancellation) {
    pool::clear_all_pools_for_test();
    auto entry = pool::entry_with_limit("http://stress-pool:8000/v1", "stress-m", 2);

    std::atomic<int> in_flight{0};
    std::atomic<int> max_in_flight{0};
    std::atomic<int> completed{0};

    constexpr int kWorkers = 10;
    std::vector<std::thread> threads;
    threads.reserve(kWorkers);
    for (int i = 0; i < kWorkers; ++i) {
        threads.emplace_back([&] {
            auto acq = entry->wait_for_slot(std::chrono::milliseconds(5000));
            ASSERT_TRUE(acq.is_ok());
            const int cur = in_flight.fetch_add(1) + 1;
            int prev = max_in_flight.load();
            while (cur > prev && !max_in_flight.compare_exchange_weak(prev, cur)) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            in_flight.fetch_sub(1);
            completed.fetch_add(1);
        });
    }
    for (auto& t : threads) t.join();

    ASSERT_EQ(completed.load(), kWorkers);
    ASSERT_TRUE(max_in_flight.load() <= 2);
    ASSERT_EQ(entry->available(), 2U);

    // Queued cancellation does not leak permits
    auto hold1 = entry->wait_for_slot(std::chrono::milliseconds(200));
    auto hold2 = entry->wait_for_slot(std::chrono::milliseconds(200));
    ASSERT_TRUE(hold1.is_ok() && hold2.is_ok());

    async::CancelToken cancel_waiter;
    std::atomic<bool> saw_cancelled{false};
    std::thread waiter([&] {
        auto r = entry->wait_for_slot(std::chrono::milliseconds(5000), &cancel_waiter);
        if (!r.is_ok() && r.error.has_value() && r.error->kind == pool::PoolErrorKind::Cancelled) {
            saw_cancelled.store(true);
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    cancel_waiter.cancel();
    waiter.join();
    ASSERT_TRUE(saw_cancelled.load());

    hold1.permit.reset();
    hold2.permit.reset();
    ASSERT_EQ(entry->available(), 2U);

    pool::clear_all_pools_for_test();
}

MARMEL_TEST(pool_call_context_and_internal_reserve_fast_calls) {
    pool::clear_all_pools_for_test();

    // ScopedCallContext nests cleanly and restores outer context on unwind
    ASSERT_FALSE(pool::current_call_context().has_value());
    {
        pool::CallContext outer;
        outer.call_class = pool::CallClass::Manager;
        pool::ScopedCallContext s1(outer);
        ASSERT_TRUE(pool::current_call_context().has_value());
        ASSERT_EQ(pool::current_call_context()->call_class, pool::CallClass::Manager);
        {
            pool::CallContext inner;
            inner.call_class = pool::CallClass::Validator;
            inner.agent = agents::Agent::Validator;
            inner.task_id = "t-77";
            pool::ScopedCallContext s2(inner);
            ASSERT_EQ(pool::current_call_context()->call_class, pool::CallClass::Validator);
            ASSERT_EQ(pool::current_call_context()->task_id.value_or(""), "t-77");
        }
        ASSERT_EQ(pool::current_call_context()->call_class, pool::CallClass::Manager);
    }
    ASSERT_FALSE(pool::current_call_context().has_value());

    // Even when primary worker slots are 100% saturated, reserve slot serves fast internal calls!
    auto entry = pool::entry_with_limit("http://internal-fast:8000/v1", "fast-m", 1);
    auto primary = entry->wait_for_slot(std::chrono::milliseconds(200));
    ASSERT_TRUE(primary.is_ok());
    ASSERT_EQ(entry->available(), 0U);

    auto fast = entry->acquire_reserve(std::chrono::milliseconds(200));
    ASSERT_EQ(fast.kind, pool::ReserveOutcomeKind::Acquired);
    ASSERT_TRUE(fast.permit.has_value());
    fast.permit.reset();
    primary.permit.reset();

    pool::clear_all_pools_for_test();
}

MARMEL_TEST(preemption_ack_timeout_never_cancels_healthy_stream_and_abort_matching_still_reaches_it) {
    pool::clear_all_pools_for_test();

    auto entry = pool::entry_with_limit("http://preempt-timeout:8000/v1", "m-slow", 1);
    auto held = entry->wait_for_slot(std::chrono::milliseconds(100));
    ASSERT_TRUE(held.is_ok());

    async::CancelToken slow_tok;
    auto slow_sink = preemption::PreemptibleStreamSink::register_full(
        "coder-t-slow", std::string("coder"), std::string("t-slow"), slow_tok, "m-slow");

    // Nobody calls poll_control() on slow_sink, so ACK deadline expires!
    // Upstream invariant: NEVER cancel slow_tok on ACK timeout; preserve it as running_count() == 1!
    auto guard = preemption::preempt_conflicting_stream_on_backend(
        std::string_view("http://preempt-timeout:8000/v1"),
        "m-slow",
        "quick question",
        std::chrono::milliseconds(40));

    ASSERT_FALSE(slow_tok.is_cancelled());
    ASSERT_EQ(guard.paused_count(), 0U);
    ASSERT_EQ(guard.running_count(), 1U);

    // Explicit abort_matching STILL reaches and cancels the preserved running handle!
    guard.abort_matching(std::string_view("coder"), std::string_view("t-slow"));
    ASSERT_TRUE(slow_tok.is_cancelled());

    slow_sink.reset();
    held.permit.reset();
    pool::clear_all_pools_for_test();
}

MARMEL_TEST(workers_dual_filter_cancel_and_completed_ring_cap_eviction) {
    clear_all_workers_for_test();

    async::CancelToken t1, t2, t3;
    auto g1 = register_active_worker_with_token("coder", "t-100", "code a", t1);
    auto g2 = register_active_worker_with_token("coder", "t-200", "code b", t2);
    auto g3 = register_active_worker_with_token("researcher", "t-100", "research a", t3);

    // Dual-filter AND semantics: agent="coder" AND task="t-100" cancels ONLY g1!
    const bool hit = cancel_active_worker(std::string_view("coder"), std::string_view("t-100"));
    ASSERT_TRUE(hit);
    ASSERT_TRUE(t1.is_cancelled());
    ASSERT_FALSE(t2.is_cancelled());
    ASSERT_FALSE(t3.is_cancelled());

    // Non-matching AND pair cancels nothing
    ASSERT_FALSE(cancel_active_worker(std::string_view("researcher"), std::string_view("t-200")));
    ASSERT_FALSE(t2.is_cancelled());
    ASSERT_FALSE(t3.is_cancelled());

    // Complete all three
    g1.set_final_status("Aborted");
    g2.set_final_status("Approved");
    g3.set_final_status("Approved");
    clear_all_workers_for_test();

    // Insert 24 completed restored workers -> enforce_completed_ring_cap trims to MAX_COMPLETED_WORKERS (20)
    for (std::uint64_t i = 1; i <= 24; ++i) {
        WorkerEntry e;
        e.key = "coder-c-" + std::to_string(i);
        e.info.agent_name = "coder";
        e.info.status = "Approved";
        e.is_active = false;
        e.completed_seq = i;
        e.worker_id_seq_value = i;
        insert_restored_worker(std::move(e));
    }
    const auto all_after = list_all_workers();
    ASSERT_TRUE(all_after.size() <= 20U);
    clear_all_workers_for_test();
}

MARMEL_TEST(notice_capacity_eviction_routing_identity_and_llm_reply_evaluation) {
    notice::clear_all_notices_for_test();
    notice::reset_notice_clock_for_test();

    // 1. Routing identity handles effective_key, natural_key, task_id, and agent_name
    auto rid = notice::worker_routing_identity("coder-t-009#2");
    ASSERT_TRUE(rid.routes("coder-t-009#2"));
    ASSERT_TRUE(rid.routes("coder-t-009"));
    ASSERT_TRUE(rid.routes("t-009"));
    ASSERT_TRUE(rid.routes("coder"));
    ASSERT_FALSE(rid.routes("researcher-t-009"));
    ASSERT_FALSE(rid.routes("t-010"));

    // 2. Overflow inbox beyond INBOX_CAPACITY (64) evicts oldest and reports evicted IDs
    const auto stats_before = notice::notice_lifecycle_stats();
    std::vector<std::string> all_evicted;
    for (std::size_t i = 0; i < notice::INBOX_CAPACITY + 5; ++i) {
        notice::SteerNotice n;
        n.notice_id = notice::next_notice_id();
        n.target_worker = "coder-overflow";
        n.user_inquiry = "msg " + std::to_string(i);
        n.created_at_ms = notice::notice_now_ms();
        auto ev = notice::post_notice_to_worker_tracked(std::move(n));
        all_evicted.insert(all_evicted.end(), ev.begin(), ev.end());
    }
    ASSERT_EQ(all_evicted.size(), 5U);
    const auto stats_after = notice::notice_lifecycle_stats();
    ASSERT_TRUE(stats_after.capacity_evicted >= stats_before.capacity_evicted + 5);

    auto drained = notice::drain_notices_for_worker("coder-overflow");
    ASSERT_EQ(drained.size(), notice::INBOX_CAPACITY);

    // 3. Arbitrator-mediated reply evaluation over MockHttpServer (SynthesizeResponse + AskFollowUp)
    std::atomic<int> eval_step{0};
    MockHttpServer srv([&](const HttpRequest&) -> HttpResponse {
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        if (++eval_step == 1) {
            r.stream_chunks = {make_sse_chat_response(
                R"({"decision":"SynthesizeResponse","response":"Coder confirmed tests are green."})")};
        } else {
            r.stream_chunks = {make_sse_chat_response(
                R"({"decision":"AskFollowUp","follow_up_prompt":"Which file failed?","user_status":"Asking follow-up"})")};
        }
        return r;
    });

    llm::ChatClient client(srv.v1_url(), "eval-m");
    notice::SteerNotice orig;
    orig.notice_id = "notice-500";
    orig.target_worker = "coder-t-1";
    orig.user_inquiry = "Are tests passing?";
    notice::SteerNoticeReply rep;
    rep.notice_id = "notice-500";
    rep.worker_tag = "coder-t-1";
    rep.reply_message = "Yes, 100% green.";

    auto ev1 = notice::evaluate_worker_reply(client, orig, rep);
    ASSERT_EQ(ev1.decision, "SynthesizeResponse");
    ASSERT_EQ(ev1.response.value_or(""), "Coder confirmed tests are green.");

    auto ev2 = notice::evaluate_worker_reply(client, orig, rep);
    ASSERT_EQ(ev2.decision, "AskFollowUp");
    ASSERT_EQ(ev2.follow_up_prompt.value_or(""), "Which file failed?");

    notice::clear_all_notices_for_test();
}

MARMEL_TEST(steer_bridge_sleep_budget_drain_safety_and_decision_parsing) {
    // 1. SleepBudget caps at MAX_CHAINED_SLEEP_EXTENSIONS (3) and MAX_CHAINED_SLEEP_SECONDS (300)
    ui::bridge::SleepBudget budget;
    ASSERT_TRUE(budget.can_extend(100));
    budget.record(100);
    ASSERT_TRUE(budget.can_extend(100));
    budget.record(100);
    ASSERT_TRUE(budget.can_extend(100));
    budget.record(100);
    ASSERT_FALSE(budget.can_extend(1)); // Both 3 extensions and 300s exhausted!

    ui::bridge::SleepBudget budget2;
    budget2.record(250);
    ASSERT_TRUE(budget2.can_extend(50));
    budget2.record(50); // total_secs = 300 == MAX_CHAINED_SLEEP_SECONDS -> remaining 0s
    ASSERT_FALSE(budget2.can_extend(1));

    // 2. SteerDecision::parse handles markdown fences & <think> prefixes
    auto fenced = steer::SteerDecision::parse(
        "<think>analyzing user msg</think>\n```json\n"
        R"({"decision":"AbortImmediately","response":"Stopping all work."})"
        "\n```");
    ASSERT_TRUE(fenced.has_value());
    ASSERT_EQ(fenced->decision, "AbortImmediately");
    ASSERT_EQ(fenced->response.value_or(""), "Stopping all work.");

    // 3. drain_steer_arbitration_events_with_transcript MUST handle Finished with
    //    `forwarded` non-empty and `trace == std::nullopt` with ZERO UB!
    ui::bridge::SteerArbChannel ch;
    ui::bridge::SteerArbEvent ev_fin;
    ev_fin.kind = ui::bridge::SteerArbEventKind::Finished;
    ev_fin.decision = steer::SteerDecision{};
    ev_fin.decision->decision = "ForwardToWorker";
    ev_fin.trace = std::nullopt;
    ev_fin.forwarded = {{"coder-t-1", "notice-7"}};
    ev_fin.abort_turn = false;
    ch.push(std::move(ev_fin));

    ui::bridge::SteerArbEvent ev_abort;
    ev_abort.kind = ui::bridge::SteerArbEventKind::AbortRequested;
    ev_abort.abort_turn = true;
    ch.push(std::move(ev_abort));

    ui::bridge::SteerArbEvent ev_q;
    ev_q.kind = ui::bridge::SteerArbEventKind::QueueSteer;
    ev_q.text = "please prioritize tests";
    ch.push(std::move(ev_q));

    std::ostringstream out_ss;
    ui::raw::RawRenderer renderer(&out_ss);
    std::vector<std::string> steer_queue;
    ui::UiTranscript transcript;
    auto drained = ui::bridge::drain_steer_arbitration_events_with_transcript(
        ch, renderer, steer_queue, &transcript);
    ASSERT_TRUE(drained.abort_turn);
    ASSERT_EQ(steer_queue.size(), 1U);
    ASSERT_EQ(steer_queue[0], "please prioritize tests");
}

MARMEL_TEST_MAIN()

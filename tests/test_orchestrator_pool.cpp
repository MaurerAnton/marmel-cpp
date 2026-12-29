// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive unit & integration tests for orchestrator: concurrency pool
// (FIFO caps, internal reserve, multi-backend spillover/health), workers &
// cooperative pause, notices (TTL, capacity, reply validation, LLM eval),
// conditional stream preemption, and steer arbitrator.

#include "common/mock_http_server.hpp"
#include "common/test_harness.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

#include "marmel/config.hpp"
#include "marmel/llm/client.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/delegate.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/pool.hpp"
#include "marmel/orchestrator/preemption.hpp"
#include "marmel/orchestrator/steer.hpp"
#include "marmel/orchestrator/workers.hpp"

using namespace marmel;
using namespace marmel::orchestrator;
using namespace marmel::test;

MARMEL_TEST(pool_fifo_queue_positions_and_timeout) {
    pool::clear_all_pools_for_test();
    auto entry = pool::entry_with_limit("http://pool-fifo:8000/v1", "m1", 1);

    auto first = entry->wait_for_slot(std::chrono::milliseconds(500));
    ASSERT_TRUE(first.is_ok());
    ASSERT_EQ(entry->available(), 0U);

    // Timeout while saturated
    auto timed = entry->wait_for_slot(std::chrono::milliseconds(40));
    ASSERT_FALSE(timed.is_ok());
    ASSERT_TRUE(timed.error.has_value());
    ASSERT_EQ(timed.error->kind, pool::PoolErrorKind::QueueTimeout);

    // Two waiters observe FIFO completion order
    std::mutex order_mu;
    std::vector<int> acquired_order;
    std::vector<pool::QueuePosition> seen_positions;

    std::thread w1([&] {
        auto r = entry->wait_for_slot(std::chrono::milliseconds(2000), nullptr,
                                      [&](pool::QueuePosition qp) {
                                          std::lock_guard<std::mutex> lk(order_mu);
                                          seen_positions.push_back(qp);
                                      });
        if (r.is_ok()) {
            std::lock_guard<std::mutex> lk(order_mu);
            acquired_order.push_back(1);
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    std::thread w2([&] {
        auto r = entry->wait_for_slot(std::chrono::milliseconds(2000));
        if (r.is_ok()) {
            std::lock_guard<std::mutex> lk(order_mu);
            acquired_order.push_back(2);
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    // Release first slot so w1 then w2 run in FIFO order
    first.permit.reset();
    w1.join();
    w2.join();

    ASSERT_EQ(acquired_order, (std::vector<int>{1, 2}));
    ASSERT_FALSE(seen_positions.empty());
    ASSERT_EQ(seen_positions[0].position, 1U);
    pool::clear_all_pools_for_test();
}

MARMEL_TEST(pool_reserve_and_multi_backend_spillover) {
    pool::clear_all_pools_for_test();
    pool::reset_active_workers();
    pool::clear_unhealthy_backends_for_test();

    auto entry = pool::entry_with_limit("http://reserve-host:8000/v1", "m2", 1);
    auto r1 = entry->acquire_reserve(std::chrono::milliseconds(200));
    ASSERT_EQ(r1.kind, pool::ReserveOutcomeKind::Acquired);
    ASSERT_TRUE(r1.permit.has_value());

    // Reserve full -> fails open after short timeout instead of deadlocking
    auto r2 = entry->acquire_reserve(std::chrono::milliseconds(30));
    ASSERT_EQ(r2.kind, pool::ReserveOutcomeKind::FailedOpen);
    r1.permit.reset();

    // Multi-backend selection with unhealthy failover
    std::vector<std::string> backends = {
        "http://backend-a:8000/v1",
        "http://backend-b:8000/v1",
    };
    pool::mark_backend_unhealthy(backends[0]);
    ASSERT_FALSE(pool::is_backend_healthy(backends[0]));
    auto [chosen, lease] = pool::select_backend_with_lease(backends, "m2");
    ASSERT_EQ(chosen, backends[1]);
    ASSERT_EQ(pool::active_worker_count(backends[1], "m2"), 1U);

    pool::clear_unhealthy_backends_for_test();
    pool::clear_all_pools_for_test();
}

MARMEL_TEST(workers_registry_disambiguation_floors_and_pause) {
    clear_all_workers_for_test();
    seed_worker_id_floor(50);
    ASSERT_TRUE(worker_id_floor() >= 50);

    async::CancelToken tok1;
    async::CancelToken tok2;
    auto g1 = register_active_worker_with_token("coder", "t-001", "build parser", tok1);
    auto g2 = register_active_worker_with_token("coder", "t-001", "duplicate task", tok2);
    ASSERT_NE(g1.key(), g2.key());
    ASSERT_TRUE(has_active_workers());

    update_active_worker_context(g1.key(), 1234);
    ASSERT_EQ(get_active_worker_tokens(g1.key()), 1234U);
    increment_worker_implementation_turns(g1.key());
    record_worker_validation_round(g1.key(), "fix edge case");

    auto ent = get_worker_entry(g1.key());
    ASSERT_TRUE(ent.has_value());
    ASSERT_EQ(ent->info.implementation_turns, 1U);
    ASSERT_EQ(ent->info.validation_rounds, 1U);
    ASSERT_EQ(ent->info.latest_validator_feedback.value_or(""), "fix edge case");

    // Cooperative pause and resume
    ASSERT_FALSE(worker_pause::set_paused(g1.key(), true).has_value());
    ASSERT_TRUE(worker_pause::is_paused(g1.key()));
    std::atomic<bool> resumed{false};
    std::thread waiter([&] {
        bool ok = worker_pause::wait(g1.key(), tok1);
        resumed.store(ok);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    ASSERT_FALSE(resumed.load());
    ASSERT_FALSE(worker_pause::set_paused(g1.key(), false).has_value());
    waiter.join();
    ASSERT_TRUE(resumed.load());

    g1.set_final_status("Approved");
    clear_all_workers_for_test();
}

MARMEL_TEST(notice_ttl_capacity_routing_and_reply_validation) {
    notice::clear_all_notices_for_test();
    notice::reset_notice_clock_for_test();
    notice::seed_notice_id_floor(10);

    std::string id1 = notice::next_notice_id();
    ASSERT_EQ(id1, "notice-10");

    notice::SteerNotice n;
    n.notice_id = id1;
    n.target_worker = "coder-t-001";
    n.user_inquiry = "How is progress?";
    n.created_at_ms = notice::notice_now_ms();
    notice::post_notice_to_worker(n);

    // Worker mismatch rejected
    auto bad_worker = notice::record_worker_reply_for_notice(id1, "researcher-t-002", "wrong");
    ASSERT_FALSE(bad_worker.is_ok());
    ASSERT_EQ(bad_worker.rejection->kind, notice::NoticeReplyRejectionKind::WorkerMismatch);

    // Unknown notice id rejected
    auto unknown = notice::record_worker_reply_for_notice("notice-999", "coder-t-001", "hi");
    ASSERT_FALSE(unknown.is_ok());
    ASSERT_EQ(unknown.rejection->kind, notice::NoticeReplyRejectionKind::UnknownNoticeId);

    // Draining delivers notice to matching worker
    auto drained = notice::drain_notices_for_worker("coder-t-001");
    ASSERT_EQ(drained.size(), 1U);
    ASSERT_EQ(drained[0].notice_id, id1);
    std::string formatted = notice::format_notices_for_worker(drained);
    ASSERT_CONTAINS(formatted, id1);

    // Valid reply succeeds once; duplicate reply rejected
    auto ok_reply = notice::record_worker_reply_for_notice(id1, "coder-t-001", "Almost done!");
    ASSERT_TRUE(ok_reply.is_ok());
    auto dup = notice::record_worker_reply_for_notice(id1, "coder-t-001", "Again");
    ASSERT_FALSE(dup.is_ok());
    ASSERT_EQ(dup.rejection->kind, notice::NoticeReplyRejectionKind::AlreadyReplied);

    // TTL expiry via virtual test clock
    notice::SteerNotice exp;
    exp.notice_id = notice::next_notice_id();
    exp.target_worker = "coder-t-001";
    exp.user_inquiry = "Old question";
    exp.created_at_ms = notice::notice_now_ms();
    notice::post_notice_to_worker(exp);
    notice::advance_notice_clock_ms(static_cast<std::int64_t>(notice::NOTICE_TTL_MS + 1000));
    ASSERT_TRUE(notice::drain_notices_for_worker("coder-t-001").empty());

    notice::reset_notice_clock_for_test();
    notice::clear_all_notices_for_test();
}

MARMEL_TEST(preemption_skips_when_spare_capacity_and_pauses_when_saturated) {
    pool::clear_all_pools_for_test();
    ASSERT_TRUE(preemption::models_conflict("qwen-3.8", "qwen-3.8"));
    ASSERT_FALSE(preemption::models_conflict("qwen-3.8", "gpt-4o"));

    // Spare capacity -> pause_conflicting_streams skips pausing
    auto entry_spare = pool::entry_with_limit("http://preempt-spare:8000/v1", "m-shared", 2);
    auto sink1 = preemption::PreemptibleStreamSink::register_stream("coder-t-1", "m-shared");
    auto g_spare = preemption::pause_conflicting_streams(
        "http://preempt-spare:8000/v1", "m-shared", "status?", std::chrono::milliseconds(100));
    ASSERT_EQ(g_spare.paused_count(), 0U);
    sink1.reset();

    // Saturated capacity -> pauses matching stream until guard drops
    auto entry_sat = pool::entry_with_limit("http://preempt-sat:8000/v1", "m-sat", 1);
    auto held = entry_sat->wait_for_slot(std::chrono::milliseconds(100));
    ASSERT_TRUE(held.is_ok());

    auto sink2 = preemption::PreemptibleStreamSink::register_stream("coder-t-2", "m-sat");
    std::atomic<bool> saw_pause{false};
    std::atomic<bool> finished_pause{false};
    std::thread worker([&] {
        for (int i = 0; i < 60; ++i) {
            auto ctrl = sink2->poll_control();
            if (ctrl.kind == llm::StreamControlKind::Pause) {
                saw_pause.store(true);
                auto action = sink2->on_pause(ctrl.user_input);
                ASSERT_EQ(action, llm::PauseAction::Resume);
                finished_pause.store(true);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });

    {
        auto g_sat = preemption::pause_conflicting_streams(
            "http://preempt-sat:8000/v1", "m-sat", "check status", std::chrono::milliseconds(500));
        ASSERT_EQ(g_sat.paused_count(), 1U);
    }
    worker.join();
    ASSERT_TRUE(saw_pause.load());
    ASSERT_TRUE(finished_pause.load());

    held.permit.reset();
    pool::clear_all_pools_for_test();
}

MARMEL_TEST(steer_extractor_decision_parse_and_arbitration) {
    steer::StreamingResponseExtractor ext;
    std::string out;
    out += ext.feed(R"({"decision":"DirectAnswer","res)");
    out += ext.feed(R"(ponse":"Hello \"user\"!\nAll good."})");
    ASSERT_EQ(out, "Hello \"user\"!\nAll good.");
    ASSERT_TRUE(ext.finished());

    auto dec = steer::SteerDecision::parse(
        R"({"decision":"AnswerAndForward","response":"Asking coder.","subtasks":[{"tool_call_id":"coder-t-1","action":"forward_notice","message":"Check build"}]})");
    ASSERT_TRUE(dec.has_value());
    ASSERT_EQ(dec->decision, "AnswerAndForward");
    ASSERT_EQ(dec->subtasks.size(), 1U);
    ASSERT_EQ(steer::normalize_steer_subtask_action(dec->subtasks[0].action).value(),
              steer::SteerSubtaskAction::ForwardNotice);

    ASSERT_TRUE(steer::steering_entry_is_pending("Forwarded notice notice-1 to coder — awaiting specialist reply."));
    ASSERT_FALSE(steer::steering_entry_is_pending("The coder finished and all tests pass."));

    // Full arbitrate_steer over MockHttpServer
    MockHttpServer srv([](const HttpRequest&) -> HttpResponse {
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        r.stream_chunks = {
            make_sse_chat_response(R"({"decision":"DirectAnswer","response":"Everything is on track."})")
        };
        return r;
    });

    llm::ChatClient client(srv.v1_url(), "arb-model");
    steer::SteerContext ctx;
    ctx.main_goal = "Build marmel-cpp";
    ctx.user_message = "Status?";
    auto outcome = steer::arbitrate_steer(client, ctx, false);
    ASSERT_EQ(outcome.kind, steer::SteerOutcomeKind::Decided);
    ASSERT_TRUE(outcome.decision.has_value());
    ASSERT_EQ(outcome.decision->response.value_or(""), "Everything is on track.");
}

MARMEL_TEST_MAIN()

// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive unit & integration tests for net (http, retry, sse) and llm
// (thinking demuxer, recovery clamping, ChatClient streaming, mid-stream retry
// ban, content_filter, watchdogs, and chat_client_turn).

#include "common/mock_http_server.hpp"
#include "common/test_harness.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "marmel/llm/client.hpp"
#include "marmel/llm/stream.hpp"
#include "marmel/llm/thinking.hpp"
#include "marmel/net/http.hpp"
#include "marmel/net/retry.hpp"
#include "marmel/net/sse.hpp"

using namespace marmel;
using namespace marmel::llm;
using namespace marmel::net;
using namespace marmel::test;

MARMEL_TEST(sse_parser_chunk_boundaries_and_multiline_data) {
    SseParser parser;
    std::vector<SseEvent> events;
    auto collect = [&](const SseEvent& ev) {
        events.push_back(ev);
        return true;
    };

    // Split across arbitrary byte boundaries including CRLF and comments
    ASSERT_TRUE(parser.feed(": keep-alive\r\n", collect));
    ASSERT_TRUE(parser.feed("event: cus", collect));
    ASSERT_TRUE(parser.feed("tom\r\ndata: line1\r\nda", collect));
    ASSERT_TRUE(parser.feed("ta: line2\r\n\r\ndata: [DONE]\n", collect));
    ASSERT_TRUE(parser.finish(collect));

    ASSERT_EQ(events.size(), 2U);
    ASSERT_EQ(events[0].event_type, "custom");
    ASSERT_EQ(events[0].data, "line1\nline2");
    ASSERT_EQ(events[1].data, "[DONE]");
}

MARMEL_TEST(retry_with_backoff_retries_transient_only) {
    std::atomic<int> attempts{0};
    auto ok = retry_with_backoff<int, std::string>(
        3, 5, "unit-ok",
        [&](std::uint32_t) -> RetryResult<int, std::string> {
            int n = ++attempts;
            if (n < 3) return {std::nullopt, std::string("transient")};
            return {99, std::nullopt};
        },
        [](const std::string& e) { return e == "transient"; },
        [](const std::string& e) { return e; });
    ASSERT_TRUE(ok.is_ok());
    ASSERT_EQ(*ok.ok, 99);
    ASSERT_EQ(attempts.load(), 3);

    attempts.store(0);
    auto terminal = retry_with_backoff<int, std::string>(
        3, 5, "unit-term",
        [&](std::uint32_t) -> RetryResult<int, std::string> {
            ++attempts;
            return {std::nullopt, std::string("fatal")};
        },
        [](const std::string& e) { return e == "transient"; },
        [](const std::string& e) { return e; });
    ASSERT_FALSE(terminal.is_ok());
    ASSERT_EQ(attempts.load(), 1);
}

MARMEL_TEST(thinking_demuxer_tags_split_across_chunks) {
    ThinkingDemuxer d;
    std::string streamed_think;
    std::string streamed_content;
    auto emit = [&](DeltaKind k, std::string_view s) {
        if (k == DeltaKind::Thinking) streamed_think.append(s);
        else streamed_content.append(s);
    };

    const char* chunks[] = {
        "<thi", "nk>step 1 ", "and step 2</th", "ink>Final ", "answer."
    };
    for (const char* c : chunks) {
        (void)d.push_delta(c, emit);
    }
    d.finish_delta(emit);

    ASSERT_EQ(d.thinking(), "step 1 and step 2");
    ASSERT_EQ(d.content(), "Final answer.");
    ASSERT_EQ(streamed_think, "step 1 and step 2");
    ASSERT_EQ(streamed_content, "Final answer.");
}

MARMEL_TEST(recovery_clamping_respects_provider_bounds) {
    types::ChatRequest req;
    req.model = "test";
    req.temperature = 1.95f;
    req.frequency_penalty = 1.8f;
    req.top_p = 1.5f;

    auto out = apply_recovery_report(req, RecoveryAdjustment{0.5f, 0.2f});
    ASSERT_TRUE(out.request.temperature.has_value());
    ASSERT_TRUE(*out.request.temperature <= MAX_TEMPERATURE);
    ASSERT_TRUE(out.request.frequency_penalty.has_value());
    ASSERT_TRUE(*out.request.frequency_penalty <= MAX_PENALTY);
    ASSERT_TRUE(out.request.top_p.has_value());
    ASSERT_TRUE(*out.request.top_p <= MAX_TOP_P);
    ASSERT_FALSE(out.clamps.empty());

    // Non-finite input must be clamped cleanly
    req.temperature = std::numeric_limits<float>::quiet_NaN();
    auto out_nan = apply_recovery_report(req);
    ASSERT_TRUE(std::isfinite(out_nan.request.temperature.value_or(0.0f)));
}

MARMEL_TEST(chat_client_streaming_content_reasoning_and_tool_calls) {
    MockHttpServer server([](const HttpRequest& req) -> HttpResponse {
        Json body = Json::parse(req.body);
        HttpResponse resp;
        resp.status = 200;
        resp.content_type = "text/event-stream";
        if (body["messages"].as_array().size() == 1) {
            resp.stream_chunks = {
                make_sse_chat_response("Hello from C++20!", "Plan carefully.", "stop")
            };
        } else {
            resp.stream_chunks = {
                make_sse_tool_call_response("call_9", "read_file", R"({"path":"README.md"})", "Checking file.")
            };
        }
        return resp;
    });

    ChatClient client(server.v1_url(), "mock-model");
    client.with_retry_base_ms(5);

    // 1. Content + reasoning
    types::ChatRequest req1;
    req1.model = "mock-model";
    req1.stream = true;
    req1.messages.push_back(types::Message::user("hi"));

    std::string deltas;
    auto res1 = client.chat_stream(req1, [&](std::string_view d) {
        deltas.append(d);
        return true;
    });
    ASSERT_TRUE(res1.is_ok());
    ASSERT_TRUE(res1.reply->is_success());
    ASSERT_EQ(res1.reply->content, "Hello from C++20!");
    ASSERT_EQ(res1.reply->reasoning, "Plan carefully.");
    ASSERT_CONTAINS(deltas, "Hello from C++20!");

    // 2. Streaming tool call delta assembly
    types::ChatRequest req2 = req1;
    req2.messages.push_back(types::Message::user("read readme"));
    auto res2 = client.chat(req2);
    ASSERT_TRUE(res2.is_ok());
    ASSERT_EQ(res2.reply->tool_calls.size(), 1U);
    ASSERT_EQ(res2.reply->tool_calls[0].id, "call_9");
    ASSERT_EQ(res2.reply->tool_calls[0].function.name, "read_file");
    ASSERT_EQ(res2.reply->tool_calls[0].function.arguments, R"({"path":"README.md"})");
}

MARMEL_TEST(chat_client_retries_503_before_first_token_but_never_mid_stream) {
    // Part A: pre-token 503 retries and succeeds
    std::atomic<int> pre_attempts{0};
    MockHttpServer srv_pre([&](const HttpRequest&) -> HttpResponse {
        HttpResponse r;
        if (++pre_attempts == 1) {
            r.status = 503;
            r.body = "overloaded";
            return r;
        }
        r.status = 200;
        r.content_type = "text/event-stream";
        r.stream_chunks = {make_sse_chat_response("recovered")};
        return r;
    });

    ChatClient c1(srv_pre.v1_url(), "m");
    c1.with_retry_base_ms(5);
    types::ChatRequest req;
    req.model = "m";
    req.stream = true;
    req.messages.push_back(types::Message::user("ping"));
    auto r1 = c1.chat(req);
    ASSERT_TRUE(r1.is_ok());
    ASSERT_EQ(r1.reply->content, "recovered");
    ASSERT_EQ(pre_attempts.load(), 2);

    // Part B: abrupt drop AFTER delivering a token MUST NOT retry
    std::atomic<int> mid_attempts{0};
    MockHttpServer srv_mid([&](const HttpRequest&) -> HttpResponse {
        ++mid_attempts;
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        r.stream_chunks = {
            "data: {\"id\":\"1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"partial\"},\"finish_reason\":null}]}\n\n"
        };
        r.drop_connection_abruptly = true;
        return r;
    });

    ChatClient c2(srv_mid.v1_url(), "m");
    c2.with_retry_base_ms(5);
    auto r2 = c2.chat(req);
    ASSERT_FALSE(r2.is_ok());
    ASSERT_EQ(mid_attempts.load(), 1);
}

MARMEL_TEST(chat_client_content_filter_stops_immediately) {
    std::atomic<int> attempts{0};
    MockHttpServer srv([&](const HttpRequest&) -> HttpResponse {
        ++attempts;
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        r.stream_chunks = {make_sse_chat_response("", "", "content_filter")};
        return r;
    });

    ChatClient c(srv.v1_url(), "m");
    c.with_retry_base_ms(5);
    StreamConfig scfg;
    scfg.model = "m";
    VecSink sink;
    auto res = chat_client_turn(c, {types::Message::user("test")}, scfg, sink);
    ASSERT_FALSE(res.is_ok());
    ASSERT_TRUE(res.error.has_value());
    ASSERT_EQ(res.error->kind, ChatErrorKind::Filtered);
    ASSERT_EQ(attempts.load(), 1);
}

MARMEL_TEST(chat_client_reasoning_effort_and_turn_sink) {
    std::string captured_body;
    MockHttpServer srv([&](const HttpRequest& req) -> HttpResponse {
        captured_body = req.body;
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        r.stream_chunks = {make_sse_chat_response("<think>deep</think>Answer", "", "stop")};
        return r;
    });

    ChatClient c(srv.v1_url(), "m");
    StreamConfig scfg;
    scfg.model = "m";
    scfg.reasoning_effort = "high";
    scfg.preserve_thinking = true;
    VecSink sink;

    auto res = chat_client_turn(c, {types::Message::user("question")}, scfg, sink);
    ASSERT_TRUE(res.is_ok());
    ASSERT_EQ(sink.thinking(), "deep");
    ASSERT_EQ(sink.content(), "Answer");

    Json req_json = Json::parse(captured_body);
    ASSERT_EQ(req_json["reasoning_effort"].as_string(), "high");
}

MARMEL_TEST(build_request_does_not_mutate_recovery_only_chat_client_turn_does) {
    StreamConfig scfg;
    scfg.model = "m";
    scfg.temperature = 0.85f;
    scfg.frequency_penalty = 0.0f;
    scfg.presence_penalty = 0.0f;
    scfg.recovery = true;

    // Direct build_request MUST NOT mutate sampling parameters even when cfg.recovery is true
    const auto msgs = std::vector<types::Message>{types::Message::user("hi")};
    types::ChatRequest direct = build_request(msgs, scfg, std::vector<types::ToolDef>{});
    ASSERT_TRUE(direct.temperature.has_value());
    ASSERT_TRUE(direct.frequency_penalty.has_value());
    ASSERT_TRUE(direct.presence_penalty.has_value());
    ASSERT_TRUE(std::fabs(*direct.temperature - 0.85f) < 1e-5f);
    ASSERT_TRUE(std::fabs(*direct.frequency_penalty - 0.0f) < 1e-5f);
    ASSERT_TRUE(std::fabs(*direct.presence_penalty - 0.0f) < 1e-5f);

    // chat_client_turn applies recovery on turn 1, then clears recovery on subsequent nudge
    std::vector<Json> seen_requests;
    MockHttpServer srv([&](const HttpRequest& req) -> HttpResponse {
        seen_requests.push_back(Json::parse(req.body));
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        if (seen_requests.size() == 1) {
            // Empty production triggers a nudge turn where recovery must have been cleared
            r.stream_chunks = {make_sse_chat_response("", "", "stop")};
        } else {
            r.stream_chunks = {make_sse_chat_response("done", "", "stop")};
        }
        return r;
    });

    ChatClient client(srv.v1_url(), "m");
    VecSink sink;
    auto res = chat_client_turn(client, msgs, scfg, sink, std::vector<types::ToolDef>{});
    ASSERT_TRUE(res.is_ok());
    ASSERT_EQ(res.reply->content, "done");
    ASSERT_EQ(seen_requests.size(), 2U);

    // Turn 1 had apply_recovery applied (temperature +0.1, frequency_penalty +0.5, enable_thinking=false)
    const double t1 = seen_requests[0]["temperature"].as_double(0.0);
    const double fp1 = seen_requests[0]["frequency_penalty"].as_double(0.0);
    ASSERT_TRUE(std::fabs(t1 - 0.95) < 1e-3);
    ASSERT_TRUE(std::fabs(fp1 - 0.5) < 1e-3);
    ASSERT_FALSE(seen_requests[0]["enable_thinking"].as_bool(true));

    // Turn 2 (after empty-production nudge) restored base sampling params
    const double t2 = seen_requests[1]["temperature"].as_double(0.0);
    const double fp2 = seen_requests[1]["frequency_penalty"].as_double(1.0);
    ASSERT_TRUE(std::fabs(t2 - 0.85) < 1e-3);
    ASSERT_TRUE(std::fabs(fp2 - 0.0) < 1e-3);
}

MARMEL_TEST(chat_stream_resumable_fallback_continuation_on_resume_error) {
    struct PauseOnceSink : public StreamSink {
        int chunks_seen = 0;
        bool paused_once = false;
        int pause_callbacks = 0;
        std::string content;

        void emit(StreamEvent event) override {
            if (event.kind == StreamEventKind::Content) {
                content.append(event.text);
                ++chunks_seen;
            }
        }
        StreamControl poll_control() override {
            if (!paused_once && chunks_seen >= 1) {
                paused_once = true;
                return StreamControl::pause("steer: keep going");
            }
            return StreamControl::cont();
        }
        PauseAction on_pause(std::string_view) override {
            ++pause_callbacks;
            return PauseAction::Resume;
        }
    };

    std::atomic<int> req_num{0};
    MockHttpServer srv([&](const HttpRequest&) -> HttpResponse {
        const int n = ++req_num;
        HttpResponse r;
        if (n == 1) {
            // Initial stream emits two chunks so sink pauses after chunk 1
            r.status = 200;
            r.content_type = "text/event-stream";
            r.stream_chunks = {
                "data: {\"id\":\"1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hello \"},\"finish_reason\":null}]}\n\n",
                "data: {\"id\":\"1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"dropped\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n",
            };
            r.chunk_delay = std::chrono::milliseconds(15);
            return r;
        }
        if (n == 2) {
            // Primary assistant-prefill resume fails with HTTP 400 (non-retryable) -> triggers fallback continuation!
            r.status = 400;
            r.body = "assistant prefill not supported";
            return r;
        }
        // Fallback continuation succeeds!
        r.status = 200;
        r.content_type = "text/event-stream";
        r.stream_chunks = {make_sse_chat_response("world!", "", "stop")};
        return r;
    });

    ChatClient client(srv.v1_url(), "m");
    client.with_retry_base_ms(5);
    StreamConfig scfg;
    scfg.model = "m";
    PauseOnceSink sink;
    auto res = chat_client_turn(client, {types::Message::user("greet")}, scfg, sink,
                                std::vector<types::ToolDef>{});
    ASSERT_TRUE(res.is_ok());
    ASSERT_EQ(sink.pause_callbacks, 1);
    ASSERT_EQ(req_num.load(), 3);
    ASSERT_CONTAINS(res.reply->content, "Hello ");
    ASSERT_CONTAINS(res.reply->content, "world!");
}

MARMEL_TEST(chat_client_explicit_watchdogs_initial_stall_and_overall) {
    // 1. InitialTimeout (headers delayed past initial_timeout_secs=1)
    MockHttpServer srv_init([](const HttpRequest&) -> HttpResponse {
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        r.initial_delay = std::chrono::milliseconds(1600);
        r.stream_chunks = {make_sse_chat_response("late")};
        return r;
    });
    {
        ChatClient c(srv_init.v1_url(), "m");
        c.with_initial_timeout_secs(1)
            .with_stall_timeout_secs(10)
            .with_overall_timeout_secs(15)
            .with_retry_base_ms(5);
        types::ChatRequest req;
        req.model = "m";
        req.stream = true;
        req.messages.push_back(types::Message::user("slow-init"));
        auto res = c.chat(req);
        ASSERT_FALSE(res.is_ok());
        ASSERT_TRUE(res.error.has_value());
        ASSERT_EQ(res.error->kind, ChatErrorKind::InitialTimeout);
    }

    // 2. StallTimeout (first chunk arrives within initial_timeout, then silence past stall_timeout=1)
    MockHttpServer srv_stall([](const HttpRequest&) -> HttpResponse {
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        r.chunk_delay = std::chrono::milliseconds(1500);
        r.stream_chunks = {
            "data: {\"id\":\"1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"first\"},\"finish_reason\":null}]}\n\n",
            "data: {\"id\":\"1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"never\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n",
        };
        return r;
    });
    {
        ChatClient c(srv_stall.v1_url(), "m");
        c.with_initial_timeout_secs(5)
            .with_stall_timeout_secs(1)
            .with_overall_timeout_secs(15)
            .with_retry_base_ms(5);
        types::ChatRequest req;
        req.model = "m";
        req.stream = true;
        req.messages.push_back(types::Message::user("stall"));
        auto res = c.chat(req);
        ASSERT_FALSE(res.is_ok());
        ASSERT_TRUE(res.error.has_value());
        // Mid-stream stall wraps StallTimeout into non-retryable Interrupted preserving partial deltas
        ASSERT_EQ(res.error->kind, ChatErrorKind::Interrupted);
        ASSERT_EQ(res.error->deltas, 1U);
        ASSERT_CONTAINS(res.error->detail, "stream stalled");
    }

    // 3. Overall watchdog (ReadTimeout wrapped in Interrupted, NOT generic Transport!)
    //    while chunks keep trickling every 250ms
    MockHttpServer srv_overall([](const HttpRequest&) -> HttpResponse {
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        r.chunk_delay = std::chrono::milliseconds(250);
        for (int i = 0; i < 12; ++i) {
            r.stream_chunks.push_back(
                "data: {\"id\":\"1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"x\"},\"finish_reason\":null}]}\n\n");
        }
        r.stream_chunks.push_back("data: [DONE]\n\n");
        return r;
    });
    {
        ChatClient c(srv_overall.v1_url(), "m");
        c.with_initial_timeout_secs(5)
            .with_stall_timeout_secs(5)
            .with_overall_timeout_secs(1)
            .with_retry_base_ms(5);
        types::ChatRequest req;
        req.model = "m";
        req.stream = true;
        req.messages.push_back(types::Message::user("overall"));
        auto res = c.chat(req);
        ASSERT_FALSE(res.is_ok());
        ASSERT_TRUE(res.error.has_value());
        ASSERT_EQ(res.error->kind, ChatErrorKind::Interrupted);
        ASSERT_TRUE(res.error->deltas >= 1U);
        ASSERT_CONTAINS(res.error->detail, "read timeout");
    }
}

MARMEL_TEST_MAIN()

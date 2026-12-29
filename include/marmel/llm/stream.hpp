// SPDX-License-Identifier: AGPL-3.0-only
// Shared stream channel, StreamSink, TurnStreamHandler (token & thinking budgets,
// repetition detection, thinking demux, pre-emptive steering pause/resume), and
// ChatRequest assembly for Manager and specialist turns.
// Rust origin: src/llm/stream.rs.
#pragma once

#include <cstddef>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/harness/monitor.hpp"
#include "marmel/llm/client.hpp"
#include "marmel/llm/thinking.hpp"
#include "marmel/types.hpp"

namespace marmel::llm {

enum class StreamEventKind {
    Content,
    Thinking,
    Status,
};

struct StreamEvent {
    StreamEventKind kind = StreamEventKind::Content;
    std::string text;

    static StreamEvent content(std::string s) { return {StreamEventKind::Content, std::move(s)}; }
    static StreamEvent thinking(std::string s) { return {StreamEventKind::Thinking, std::move(s)}; }
    static StreamEvent status(std::string s) { return {StreamEventKind::Status, std::move(s)}; }
    bool operator==(const StreamEvent& o) const = default;
};

enum class StreamControlKind {
    Continue,
    Abort,
    Pause,
};

struct StreamControl {
    StreamControlKind kind = StreamControlKind::Continue;
    std::string user_input;

    static StreamControl cont() { return {StreamControlKind::Continue, {}}; }
    static StreamControl abort() { return {StreamControlKind::Abort, {}}; }
    static StreamControl pause(std::string input) { return {StreamControlKind::Pause, std::move(input)}; }
    bool operator==(const StreamControl& o) const = default;
};

enum class PauseAction {
    Resume,
    Abort,
};

class StreamSink {
public:
    virtual ~StreamSink() = default;
    virtual void emit(StreamEvent event) = 0;
    virtual bool is_aborted() { return false; }
    virtual StreamControl poll_control() {
        return is_aborted() ? StreamControl::abort() : StreamControl::cont();
    }
    virtual PauseAction on_pause(std::string_view /*user_input*/) { return PauseAction::Resume; }
};

class NullSink : public StreamSink {
public:
    void emit(StreamEvent /*event*/) override {}
};

class VecSink : public StreamSink {
public:
    std::vector<StreamEvent> events;

    void emit(StreamEvent event) override { events.push_back(std::move(event)); }
    std::string content() const;
    std::string thinking() const;
};

struct StreamConfig {
    std::string model;
    float temperature = 0.7f;
    float top_p = 0.9f;
    float frequency_penalty = 0.0f;
    float presence_penalty = 0.0f;
    bool preserve_thinking = false;
    bool recovery = false;
    std::vector<std::string> mcp_servers;
    std::size_t repetition_threshold = 5;
    std::size_t min_pattern_len = 5;
    std::size_t max_stream_tokens = 32768;
    std::size_t max_thinking_tokens = config::DEFAULT_MAX_THINKING_TOKENS;
    std::optional<std::string> reasoning_effort;

    static StreamConfig from_config(const config::Config& cfg);
};

class TurnStreamHandler {
public:
    std::size_t max_tokens = 32768;
    std::size_t tokens_count = 0;
    std::size_t max_thinking_tokens = config::DEFAULT_MAX_THINKING_TOKENS;
    std::size_t thinking_tokens_count = 0;
    bool budget_exceeded = false;
    bool thinking_budget_exceeded = false;
    bool rep_triggered = false;
    ThinkingDemuxer demux;
    harness::monitor::RepetitionDetector* rep_detector = nullptr;
    const async::CancelToken* cancellation_token = nullptr;
    std::optional<std::string> pause_requested;

    TurnStreamHandler(std::size_t max_tokens,
                      std::size_t max_thinking_tokens,
                      harness::monitor::RepetitionDetector* rep_detector,
                      const async::CancelToken* cancellation_token = nullptr,
                      bool preserve_thinking = false);

    static TurnStreamHandler for_sink(std::size_t max_tokens,
                                      harness::monitor::RepetitionDetector* rep_detector,
                                      bool preserve_thinking);

    static TurnStreamHandler for_sink_with_thinking_budget(
        std::size_t max_tokens,
        std::size_t max_thinking_tokens,
        harness::monitor::RepetitionDetector* rep_detector,
        bool preserve_thinking);

    std::optional<std::string> take_pause_request();

    /// Process one incoming delta with sink delivery. Returns false to stop stream.
    bool on_chunk_with_sink(std::string_view delta, StreamSink& sink);

    /// Process one incoming delta delivering to orchestrator event bus. Returns false to stop.
    bool on_chunk_to_bus(std::string_view delta,
                         std::string_view agent_name,
                         std::optional<std::string_view> task_id);

    void finish_with_sink(StreamSink& sink);
    void finish_to_bus(std::string_view agent_name, std::optional<std::string_view> task_id);
};

/// Build a ChatRequest from messages, optional explicit tool list, and StreamConfig.
/// Normalizes blank reasoning_effort to nullopt; recovery clamping is applied at
/// turn dispatch inside chat_client_turn (matching upstream Rust stream.rs).
types::ChatRequest build_request(const std::vector<types::Message>& messages,
                                 const StreamConfig& cfg,
                                 const std::optional<std::vector<types::ToolDef>>& tools = std::nullopt);

/// Drive one complete streamed turn with empty-production nudging, repetition recovery,
/// thinking-budget nudging, pre-emptive steering pause/resume, and immediate stop on content_filter.
ChatResult chat_client_turn(const ChatClient& client,
                            const std::vector<types::Message>& messages,
                            const StreamConfig& cfg,
                            StreamSink& sink,
                            const std::optional<std::vector<types::ToolDef>>& tools = std::nullopt,
                            const async::CancelToken* cancel = nullptr);

} // namespace marmel::llm

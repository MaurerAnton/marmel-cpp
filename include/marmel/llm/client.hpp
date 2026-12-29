// SPDX-License-Identifier: AGPL-3.0-only
// Streaming OpenAI-compatible ChatClient with three-tier watchdogs, retry/backoff,
// mid-stream retry ban, content_filter classification, concurrency pool integration,
// and TLS trust-store guard.
// Rust origin: src/llm/client.rs.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/types.hpp"

namespace marmel::llm {

inline constexpr std::uint64_t INITIAL_RESPONSE_WATCHDOG_SECS = 300;
inline constexpr std::uint64_t INTER_CHUNK_WATCHDOG_SECS = 300;
inline constexpr std::uint64_t OVERALL_READ_TIMEOUT_SECS = 1200;

void record_tokens_in(std::size_t count) noexcept;
void record_tokens_out(std::size_t count) noexcept;
std::pair<std::size_t, std::size_t> get_global_token_counts() noexcept;

/// Startup probe for binary: actionable message if no TLS CA trust store exists.
std::optional<std::string> http_client_startup_error();

enum class ReplyOutcome {
    Complete,
    Cancelled,
    Truncated,
    Error,
    Filtered,
};

inline constexpr bool is_success(ReplyOutcome o) noexcept { return o == ReplyOutcome::Complete; }
inline constexpr bool is_interrupted(ReplyOutcome o) noexcept {
    return o == ReplyOutcome::Cancelled || o == ReplyOutcome::Truncated;
}
std::string_view reply_outcome_as_str(ReplyOutcome o) noexcept;

enum class TerminalCause {
    Done,
    FinishReason,
    ContentFilter,
    CallerAbort,
    StreamEnd,
    Transport,
    Watchdog,
    HttpStatus,
    QueueTimeout,
};

ReplyOutcome terminal_cause_outcome(TerminalCause cause) noexcept;
bool is_content_filter_reason(std::string_view finish_reason) noexcept;

struct StreamedReply {
    std::string content;
    std::string reasoning;
    std::string raw;
    std::vector<types::ToolCall> tool_calls;
    ReplyOutcome outcome = ReplyOutcome::Truncated;
    TerminalCause cause = TerminalCause::StreamEnd;
    std::optional<std::string> finish_reason;
    std::size_t deltas = 0;
    std::size_t bytes = 0;
    std::size_t dropped_tool_calls = 0;

    bool is_success() const noexcept { return llm::is_success(outcome); }
};

enum class ChatErrorKind {
    HttpStatus,
    InitialTimeout,
    StallTimeout,
    ReadTimeout,
    Stream,
    Transport,
    Interrupted,
    QueueTimeout,
    TrustStore,
    Filtered,
};

struct ChatError {
    ChatErrorKind kind = ChatErrorKind::Transport;
    std::uint16_t status = 0;
    std::string body;
    std::string detail;
    std::size_t deltas = 0;
    std::size_t bytes = 0;
    std::uint64_t waited_secs = 0;
    std::size_t cap = 0;
    std::string backend;
    std::string model;
    std::string finish_reason;
    std::optional<StreamedReply> partial_reply;

    bool is_retryable() const noexcept;
    ReplyOutcome terminal_outcome() const noexcept;
    TerminalCause terminal_cause() const noexcept;
    std::string format() const;
};

struct ChatResult {
    std::optional<StreamedReply> reply;
    std::optional<ChatError> error;
    bool is_ok() const noexcept { return reply.has_value(); }
};

class ChatClient {
public:
    static ChatClient from_config(const config::Config& cfg);
    ChatClient(std::string backend_url, std::string model);
    ChatClient(std::string backend_url, std::string model, std::string auth_token);

    ChatClient& with_initial_timeout_secs(std::uint64_t secs);
    ChatClient& with_stall_timeout_secs(std::uint64_t secs);
    ChatClient& with_overall_timeout_secs(std::uint64_t secs);
    ChatClient& with_queue_wait_secs(std::uint64_t secs);
    ChatClient& with_reserve_wait_secs(std::uint64_t secs);
    ChatClient& with_retry_base_ms(std::uint64_t ms);
    /// Override TLS trust-store check for hermetic tests.
    ChatClient& with_trust_store_override(std::optional<std::string> err);

    std::chrono::seconds reserve_wait() const noexcept { return reserve_wait_; }
    const std::string& backend_url() const noexcept { return backend_url_; }
    const std::string& model() const noexcept { return model_; }
    const std::string& auth_token() const noexcept { return auth_token_; }

    ChatResult chat(const types::ChatRequest& req, const async::CancelToken* cancel = nullptr) const;
    ChatResult chat_stream(const types::ChatRequest& req,
                           std::function<bool(std::string_view)> on_delta,
                           const async::CancelToken* cancel = nullptr) const;

private:
    std::string backend_url_;
    std::string auth_token_;
    std::string model_;
    std::uint64_t initial_timeout_secs_ = INITIAL_RESPONSE_WATCHDOG_SECS;
    std::uint64_t stall_timeout_secs_ = INTER_CHUNK_WATCHDOG_SECS;
    std::uint64_t overall_timeout_secs_ = OVERALL_READ_TIMEOUT_SECS;
    std::chrono::seconds queue_wait_{300};
    std::chrono::seconds reserve_wait_{20};
    std::uint64_t retry_base_ms_ = 1000;
    std::optional<std::string> trust_store_override_;
    bool has_trust_store_override_ = false;
};

} // namespace marmel::llm

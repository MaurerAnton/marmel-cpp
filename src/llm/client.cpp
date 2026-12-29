// SPDX-License-Identifier: AGPL-3.0-only
// Streaming OpenAI-compatible ChatClient with three-tier watchdogs, retry/backoff,
// mid-stream retry ban, content_filter classification, concurrency pool integration,
// and TLS trust-store guard.
// Rust origin: src/llm/client.rs.

#include "marmel/llm/client.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <sstream>
#include <utility>

#include "marmel/agents/roles.hpp"
#include "marmel/debug_log.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/net/http.hpp"
#include "marmel/net/retry.hpp"
#include "marmel/net/sse.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/pool.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/text_util.hpp"

namespace marmel::llm {

namespace {

std::atomic<std::size_t> g_global_tokens_in{0};
std::atomic<std::size_t> g_global_tokens_out{0};

std::string trim_trailing_slashes(std::string_view url) {
    while (!url.empty() && url.back() == '/') {
        url.remove_suffix(1);
    }
    return std::string(url);
}

std::size_t count_reply_tokens(const std::string& content,
                               const std::string& reasoning,
                               const std::vector<types::ToolCall>& tool_calls) {
    std::optional<std::string_view> c = content.empty() ? std::nullopt : std::optional<std::string_view>(content);
    std::optional<std::string_view> r = reasoning.empty() ? std::nullopt : std::optional<std::string_view>(reasoning);
    return manager::count_assistant_tokens(c, r, tool_calls);
}

struct ToolCallAcc {
    std::optional<std::string> id;
    std::string name;
    std::string arguments;
};

struct ReadState {
    std::string content;
    std::string reasoning;
    std::string raw;
    std::map<std::size_t, ToolCallAcc> tool_calls;
    bool in_reasoning = false;
    std::optional<std::string> finish_reason;
};

struct Terminal {
    ReplyOutcome outcome = ReplyOutcome::Truncated;
    TerminalCause cause = TerminalCause::StreamEnd;
    bool log_summary = false;
    std::optional<std::string> finish_reason;

    static Terminal from_cause(TerminalCause c, bool summary) noexcept {
        return Terminal{terminal_cause_outcome(c), c, summary, std::nullopt};
    }
};

std::pair<std::vector<types::ToolCall>, std::size_t> map_to_tool_calls(
    const std::map<std::size_t, ToolCallAcc>& acc_map,
    ReplyOutcome outcome) {
    const std::size_t total = acc_map.size();
    std::vector<ToolCallAcc> named;
    named.reserve(total);
    for (const auto& [idx, acc] : acc_map) {
        (void)idx;
        if (!text_util::trim(acc.name).empty()) {
            named.push_back(acc);
        }
    }
    std::size_t dropped = total - named.size();
    if (!is_success(outcome)) {
        dropped += named.size();
        return {{}, dropped};
    }
    std::vector<types::ToolCall> calls;
    calls.reserve(named.size());
    for (auto& acc : named) {
        std::string call_id = acc.id.has_value() && !acc.id->empty()
                                  ? *acc.id
                                  : ("call_" + async::generate_uuid_v4());
        calls.push_back(types::ToolCall::make(std::move(call_id), std::move(acc.name), std::move(acc.arguments)));
    }
    return {std::move(calls), dropped};
}

StreamedReply finalize_reply(ReadState&& state,
                             std::string_view url,
                             std::string_view model,
                             std::chrono::steady_clock::time_point req_start,
                             const Terminal& terminal,
                             std::size_t delivered_deltas) {
    std::size_t args_bytes = 0;
    for (const auto& [idx, acc] : state.tool_calls) {
        (void)idx;
        args_bytes += acc.arguments.size();
    }
    const std::size_t total_bytes = state.raw.size() + args_bytes;
    auto [tool_calls, dropped_tool_calls] = map_to_tool_calls(state.tool_calls, terminal.outcome);

    if (is_success(terminal.outcome)) {
        if (terminal.log_summary) {
            async::log_info("llm::client",
                            "LLM reply completed: " + std::to_string(state.content.size()) +
                                " content chars, " + std::to_string(state.reasoning.size()) +
                                " reasoning chars, " + std::to_string(tool_calls.size()) + " tool calls");
            for (const auto& tc : tool_calls) {
                async::log_info("llm::client",
                                "Tool call parsed: " + tc.function.name + " (id: " + tc.id +
                                    ") args: " + tc.function.arguments);
            }
        }
    } else if (is_interrupted(terminal.outcome)) {
        async::log_warn("llm::client",
                        std::string("LLM reply ") + std::string(reply_outcome_as_str(terminal.outcome)) +
                            ": " + std::to_string(state.content.size()) + " content chars, " +
                            std::to_string(state.reasoning.size()) + " reasoning chars, " +
                            std::to_string(delivered_deltas) + " deltas delivered, " +
                            std::to_string(dropped_tool_calls) + " unfinished tool-call fragment(s) dropped, " +
                            "finish_reason=" + terminal.finish_reason.value_or("<none>") +
                            " — partial output, not an answer");
    } else {
        async::log_info("llm::client",
                        std::string("LLM reply ") + std::string(reply_outcome_as_str(terminal.outcome)) +
                            ": " + std::to_string(state.content.size()) + " content chars, " +
                            std::to_string(state.reasoning.size()) + " reasoning chars, " +
                            std::to_string(delivered_deltas) + " deltas delivered, finish_reason=" +
                            terminal.finish_reason.value_or("<none>") +
                            " — terminal, no usable answer, not retried");
    }

    StreamedReply reply;
    reply.content = std::move(state.content);
    reply.reasoning = std::move(state.reasoning);
    reply.raw = std::move(state.raw);
    reply.tool_calls = std::move(tool_calls);
    reply.outcome = terminal.outcome;
    reply.cause = terminal.cause;
    reply.finish_reason = terminal.finish_reason;
    reply.deltas = delivered_deltas;
    reply.bytes = total_bytes;
    reply.dropped_tool_calls = dropped_tool_calls;

    const std::size_t out_toks = count_reply_tokens(reply.content, reply.reasoning, reply.tool_calls);
    record_tokens_out(out_toks);

    const auto elapsed_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - req_start)
            .count());
    debug_log::LlmReplySummary summary;
    summary.reasoning = reply.reasoning;
    summary.content = reply.content;
    summary.tool_calls = reply.tool_calls;
    debug_log::log_llm_response(url, model, 200, elapsed_ms, summary);

    return reply;
}

StreamedReply cancelled_before_stream(std::string_view url,
                                      std::string_view model,
                                      std::chrono::steady_clock::time_point req_start,
                                      std::size_t delivered_deltas) {
    async::log_warn("llm::client",
                    "LLM request cancelled before the response body started (" +
                        std::to_string(delivered_deltas) + " deltas delivered) — reporting " +
                        std::string(reply_outcome_as_str(ReplyOutcome::Cancelled)) +
                        ", not an empty completion");
    const auto elapsed_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - req_start)
            .count());
    debug_log::log_llm_error(url, model, elapsed_ms, "cancelled before response");

    StreamedReply reply;
    reply.outcome = ReplyOutcome::Cancelled;
    reply.cause = TerminalCause::CallerAbort;
    reply.deltas = delivered_deltas;
    return reply;
}

StreamedReply cancelled_while_queued(std::string_view backend_url,
                                     std::string_view model,
                                     std::chrono::milliseconds waited) {
    async::log_warn("llm::client",
                    "LLM request cancelled while waiting for a backend slot (waited " +
                        std::to_string(waited.count() / 1000) + "s) — reporting " +
                        std::string(reply_outcome_as_str(ReplyOutcome::Cancelled)) +
                        ", not an empty completion");
    debug_log::log_llm_error(backend_url, model, static_cast<std::uint64_t>(waited.count()),
                             "cancelled while waiting for a backend slot");
    StreamedReply reply;
    reply.outcome = ReplyOutcome::Cancelled;
    reply.cause = TerminalCause::CallerAbort;
    return reply;
}

struct SlotGuard {
    std::optional<orchestrator::pool::SessionPermit> session;
    std::optional<orchestrator::pool::ReservePermit> reserve;

    void announce_acquisition() const {
        if (session.has_value()) {
            auto waited = session->waited();
            if (waited.count() <= 0) return;
            auto waited_s = static_cast<std::uint64_t>(waited.count() / 1000);
            auto free_p = session->available_permits();
            auto lim = session->limit();
            auto ctx = orchestrator::pool::current_call_context();
            std::string call_desc = ctx.has_value() ? ctx->describe() : "unclassified";
            async::log_info("llm::client",
                            "backend slot acquired after queueing (backend=" + session->backend() +
                                ", model=" + session->model() + ", cap=" + std::to_string(lim) +
                                ", waited_secs=" + std::to_string(waited_s) +
                                ", free_permits=" + std::to_string(free_p) +
                                ", call=" + call_desc + ")");
            orchestrator::emit_status("backend slot acquired after " + std::to_string(waited_s) +
                                      "s (" + std::to_string(free_p) + " of " + std::to_string(lim) + " free)");
        } else if (reserve.has_value()) {
            async::log_debug("llm::client",
                             "internal reserve slot held for this backend call (backend=" +
                                 reserve->key().first + ", model=" + reserve->key().second +
                                 ", reserve_free=" + std::to_string(reserve->reserve_available()) + ")");
        }
    }
};

void publish_worker_queue_position(
    const std::optional<std::pair<std::string, std::optional<std::string>>>& owner,
    std::optional<orchestrator::pool::QueuePosition> pos) {
    if (!owner.has_value()) return;
    std::optional<std::string_view> task_sv;
    if (owner->second.has_value()) {
        task_sv = std::string_view(*owner->second);
    }
    orchestrator::set_worker_queue_position(owner->first, task_sv, pos);
}

enum class ConsumeMark {
    Continue,
    Done,
    Aborted,
};

ConsumeMark consume_sse_event(const net::SseEvent& ev,
                              ReadState& state,
                              const std::function<bool(std::string_view)>& on_delta,
                              std::size_t& delivered_deltas) {
    if (text_util::trim(ev.data) == "[DONE]") {
        if (state.in_reasoning) {
            state.in_reasoning = false;
            if (on_delta) (void)on_delta("</think>");
        }
        return ConsumeMark::Done;
    }

    auto parsed = Json::try_parse(ev.data);
    if (!parsed.has_value()) {
        return ConsumeMark::Continue;
    }
    auto chunk = types::ChatChunk::from_json(*parsed);
    if (!chunk.has_value()) {
        return ConsumeMark::Continue;
    }

    for (const auto& choice : chunk->choices) {
        if (!state.finish_reason.has_value() && choice.finish_reason.has_value() &&
            !choice.finish_reason->empty()) {
            state.finish_reason = *choice.finish_reason;
        }
        if (choice.delta.reasoning_content.has_value() && !choice.delta.reasoning_content->empty()) {
            const std::string& r = *choice.delta.reasoning_content;
            state.reasoning.append(r);
            state.raw.append(r);
            if (!state.in_reasoning) {
                state.in_reasoning = true;
                if (on_delta && !on_delta("<think>")) {
                    return ConsumeMark::Aborted;
                }
            }
            ++delivered_deltas;
            if (on_delta && !on_delta(r)) {
                return ConsumeMark::Aborted;
            }
        }
        if (choice.delta.content.has_value() && !choice.delta.content->empty()) {
            const std::string& c = *choice.delta.content;
            if (state.in_reasoning) {
                state.in_reasoning = false;
                if (on_delta && !on_delta("</think>")) {
                    return ConsumeMark::Aborted;
                }
            }
            state.content.append(c);
            state.raw.append(c);
            ++delivered_deltas;
            if (on_delta && !on_delta(c)) {
                return ConsumeMark::Aborted;
            }
        }
        if (choice.delta.tool_calls.has_value()) {
            for (const auto& tc : *choice.delta.tool_calls) {
                ToolCallAcc& entry = state.tool_calls[tc.index];
                if (tc.id.has_value() && !tc.id->empty()) {
                    entry.id = *tc.id;
                }
                if (tc.function.has_value()) {
                    if (tc.function->name.has_value()) {
                        entry.name.append(*tc.function->name);
                    }
                    if (tc.function->arguments.has_value()) {
                        entry.arguments.append(*tc.function->arguments);
                    }
                }
            }
            ++delivered_deltas;
            if (on_delta && !on_delta("")) {
                return ConsumeMark::Aborted;
            }
        }
    }
    return ConsumeMark::Continue;
}

} // namespace

void record_tokens_in(std::size_t count) noexcept {
    g_global_tokens_in.fetch_add(count, std::memory_order_relaxed);
}

void record_tokens_out(std::size_t count) noexcept {
    g_global_tokens_out.fetch_add(count, std::memory_order_relaxed);
}

std::pair<std::size_t, std::size_t> get_global_token_counts() noexcept {
    return {
        g_global_tokens_in.load(std::memory_order_relaxed),
        g_global_tokens_out.load(std::memory_order_relaxed),
    };
}

std::optional<std::string> http_client_startup_error() {
    static const std::optional<std::string> kCached = []() -> std::optional<std::string> {
        auto probe = net::probe_tls_trust_store();
        if (!probe.available) {
            return probe.diagnostic;
        }
        return std::nullopt;
    }();
    return kCached;
}

std::string_view reply_outcome_as_str(ReplyOutcome o) noexcept {
    switch (o) {
        case ReplyOutcome::Complete: return "complete";
        case ReplyOutcome::Cancelled: return "cancelled";
        case ReplyOutcome::Truncated: return "truncated";
        case ReplyOutcome::Error: return "error";
        case ReplyOutcome::Filtered: return "filtered";
    }
    return "error";
}

ReplyOutcome terminal_cause_outcome(TerminalCause cause) noexcept {
    switch (cause) {
        case TerminalCause::Done:
        case TerminalCause::FinishReason:
            return ReplyOutcome::Complete;
        case TerminalCause::ContentFilter:
            return ReplyOutcome::Filtered;
        case TerminalCause::CallerAbort:
            return ReplyOutcome::Cancelled;
        case TerminalCause::StreamEnd:
        case TerminalCause::Transport:
        case TerminalCause::Watchdog:
            return ReplyOutcome::Truncated;
        case TerminalCause::HttpStatus:
        case TerminalCause::QueueTimeout:
            return ReplyOutcome::Error;
    }
    return ReplyOutcome::Error;
}

bool is_content_filter_reason(std::string_view finish_reason) noexcept {
    return text_util::eq_ignore_ascii_case(text_util::trim(finish_reason), "content_filter");
}

bool ChatError::is_retryable() const noexcept {
    switch (kind) {
        case ChatErrorKind::Interrupted:
        case ChatErrorKind::QueueTimeout:
        case ChatErrorKind::TrustStore:
        case ChatErrorKind::Filtered:
            return false;
        case ChatErrorKind::HttpStatus:
            return status == 503 || status == 429 || status == 502 || status == 504;
        case ChatErrorKind::InitialTimeout:
        case ChatErrorKind::StallTimeout:
        case ChatErrorKind::ReadTimeout:
        case ChatErrorKind::Stream:
        case ChatErrorKind::Transport:
            return true;
    }
    return false;
}

ReplyOutcome ChatError::terminal_outcome() const noexcept {
    switch (kind) {
        case ChatErrorKind::Interrupted: return ReplyOutcome::Truncated;
        case ChatErrorKind::Filtered: return ReplyOutcome::Filtered;
        default: return ReplyOutcome::Error;
    }
}

TerminalCause ChatError::terminal_cause() const noexcept {
    switch (kind) {
        case ChatErrorKind::HttpStatus: return TerminalCause::HttpStatus;
        case ChatErrorKind::InitialTimeout:
        case ChatErrorKind::StallTimeout:
        case ChatErrorKind::ReadTimeout:
            return TerminalCause::Watchdog;
        case ChatErrorKind::QueueTimeout: return TerminalCause::QueueTimeout;
        case ChatErrorKind::Filtered: return TerminalCause::ContentFilter;
        case ChatErrorKind::Stream:
        case ChatErrorKind::Transport:
        case ChatErrorKind::TrustStore:
        case ChatErrorKind::Interrupted:
            return TerminalCause::Transport;
    }
    return TerminalCause::Transport;
}

std::string ChatError::format() const {
    std::ostringstream oss;
    switch (kind) {
        case ChatErrorKind::HttpStatus:
            oss << "backend returned HTTP " << status << ": " << body;
            break;
        case ChatErrorKind::InitialTimeout:
            oss << "first event did not arrive within "
                << (waited_secs > 0 ? waited_secs : INITIAL_RESPONSE_WATCHDOG_SECS) << "s";
            break;
        case ChatErrorKind::StallTimeout:
            oss << "stream stalled: no tokens received for "
                << (waited_secs > 0 ? waited_secs : INTER_CHUNK_WATCHDOG_SECS) << "s";
            break;
        case ChatErrorKind::ReadTimeout:
            oss << "stream exceeded "
                << (waited_secs > 0 ? waited_secs : OVERALL_READ_TIMEOUT_SECS) << "s read timeout";
            break;
        case ChatErrorKind::Stream:
            oss << "SSE stream error: " << detail;
            break;
        case ChatErrorKind::Transport:
            oss << "transport error: " << detail;
            break;
        case ChatErrorKind::Interrupted:
            oss << "stream interrupted after " << deltas << " deltas / " << bytes
                << " bytes: " << detail;
            break;
        case ChatErrorKind::QueueTimeout:
            oss << "no backend slot for " << backend << " + " << model
                << ": queue wait expired after " << waited_secs << "s (cap " << cap
                << " session(s) per backend+model)";
            break;
        case ChatErrorKind::TrustStore:
            oss << detail << " (backend " << backend << ")";
            break;
        case ChatErrorKind::Filtered:
            oss << "backend filtered the reply: finish_reason=" << finish_reason;
            break;
    }
    return oss.str();
}

ChatClient ChatClient::from_config(const config::Config& cfg) {
    return ChatClient(cfg.backend_url, cfg.model, cfg.auth_token);
}

ChatClient::ChatClient(std::string backend_url, std::string model)
    : ChatClient(std::move(backend_url), std::move(model), "") {}

ChatClient::ChatClient(std::string backend_url, std::string model, std::string auth_token)
    : backend_url_(std::move(backend_url)),
      auth_token_(std::move(auth_token)),
      model_(std::move(model)),
      queue_wait_(orchestrator::pool::queue_wait_timeout()),
      reserve_wait_(orchestrator::pool::internal_queue_wait()) {}

ChatClient& ChatClient::with_initial_timeout_secs(std::uint64_t secs) {
    initial_timeout_secs_ = secs;
    return *this;
}

ChatClient& ChatClient::with_stall_timeout_secs(std::uint64_t secs) {
    stall_timeout_secs_ = secs;
    return *this;
}

ChatClient& ChatClient::with_overall_timeout_secs(std::uint64_t secs) {
    overall_timeout_secs_ = secs;
    return *this;
}

ChatClient& ChatClient::with_queue_wait_secs(std::uint64_t secs) {
    queue_wait_ = std::chrono::seconds(secs);
    return *this;
}

ChatClient& ChatClient::with_reserve_wait_secs(std::uint64_t secs) {
    reserve_wait_ = std::min(std::chrono::seconds(secs), orchestrator::pool::internal_queue_wait());
    return *this;
}

ChatClient& ChatClient::with_retry_base_ms(std::uint64_t ms) {
    retry_base_ms_ = ms;
    return *this;
}

ChatClient& ChatClient::with_trust_store_override(std::optional<std::string> err) {
    trust_store_override_ = std::move(err);
    has_trust_store_override_ = true;
    return *this;
}

ChatResult ChatClient::chat(const types::ChatRequest& req, const async::CancelToken* cancel) const {
    return chat_stream(req, [](std::string_view) { return true; }, cancel);
}

ChatResult ChatClient::chat_stream(const types::ChatRequest& req,
                                   std::function<bool(std::string_view)> on_delta,
                                   const async::CancelToken* cancel) const {
    if (!orchestrator::worker_pause::wait_for_current_worker()) {
        ChatError err;
        err.kind = ChatErrorKind::Transport;
        err.detail = "Worker cancelled while waiting for resume";
        return {std::nullopt, std::move(err)};
    }

    // 1. Trust-store guard BEFORE pool gate and BEFORE retry loop.
    std::optional<std::string> ts_err =
        has_trust_store_override_ ? trust_store_override_ : http_client_startup_error();
    if (ts_err.has_value()) {
        ChatError err;
        err.kind = ChatErrorKind::TrustStore;
        err.backend = backend_url_;
        err.detail = *ts_err;
        async::log_error("llm::client",
                         std::string("LLM turn terminated as ") +
                             std::string(reply_outcome_as_str(err.terminal_outcome())) + ": " +
                             err.format());
        debug_log::log_llm_error(backend_url_, model_, 0, err.format());
        return {std::nullopt, std::move(err)};
    }

    // Resolve effective cancellation token for queue wait and HTTP streaming.
    std::optional<async::CancelToken> worker_tok = orchestrator::current_worker_token();
    async::CancelToken global_tok = orchestrator::global_cancellation_token();
    const async::CancelToken* wait_cancel =
        cancel ? cancel : (worker_tok.has_value() ? &(*worker_tok) : &global_tok);

    // 2. Concurrency pool gate (held across all retry attempts).
    const auto queued_at = std::chrono::steady_clock::now();
    SlotGuard slot;
    if (auto entry = orchestrator::pool::entry_for(backend_url_, model_); entry != nullptr) {
        auto call_ctx = orchestrator::pool::current_call_context();
        if (call_ctx.has_value() && orchestrator::pool::is_internal_reserve_class(call_ctx->call_class)) {
            auto rres = entry->acquire_reserve(
                std::chrono::duration_cast<std::chrono::milliseconds>(reserve_wait_), wait_cancel);
            if (rres.kind == orchestrator::pool::ReserveOutcomeKind::Acquired && rres.permit.has_value()) {
                slot.reserve = std::move(*rres.permit);
            } else if (rres.kind == orchestrator::pool::ReserveOutcomeKind::Cancelled) {
                auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - queued_at);
                return {cancelled_while_queued(backend_url_, model_, waited), std::nullopt};
            } else {
                auto waited_s = std::chrono::duration_cast<std::chrono::seconds>(
                                    std::chrono::steady_clock::now() - queued_at)
                                    .count();
                async::log_warn("llm::client",
                                "reserve slot stayed busy for " + backend_url_ + " + " + model_ +
                                    " (waited " + std::to_string(waited_s) +
                                    "s); running this backend call un-metered");
            }
        } else {
            std::optional<std::string> attribution =
                call_ctx.has_value() ? std::optional<std::string>(call_ctx->describe()) : std::nullopt;
            std::optional<std::pair<std::string, std::optional<std::string>>> queue_owner =
                call_ctx.has_value() ? call_ctx->delegation_owner() : std::nullopt;
            std::optional<agents::Agent> deleg_agent =
                call_ctx.has_value() ? call_ctx->agent : std::nullopt;
            std::optional<std::string> deleg_task =
                call_ctx.has_value() ? call_ctx->task_id : std::nullopt;

            bool queued_reported = false;
            auto reporter = [&](orchestrator::pool::QueuePosition pos) {
                queued_reported = true;
                std::string suffix = attribution.has_value() ? (" — " + *attribution) : "";
                orchestrator::emit_status("queued for a backend slot (" +
                                          std::to_string(pos.position) + " of " +
                                          std::to_string(pos.of) + ")" + suffix);
                if (deleg_agent.has_value()) {
                    orchestrator::push_delegation_event(orchestrator::DelegationEvent::queued(
                        *deleg_agent, deleg_task, pos.position, pos.of));
                }
                publish_worker_queue_position(queue_owner, pos);
            };

            auto wait_res = entry->wait_for_slot(
                std::chrono::duration_cast<std::chrono::milliseconds>(queue_wait_),
                wait_cancel,
                reporter);
            // Always clear durable queue rank upon exiting wait_for_slot.
            publish_worker_queue_position(queue_owner, std::nullopt);

            if (!wait_res.is_ok()) {
                const auto& pe = *wait_res.error;
                if (pe.kind == orchestrator::pool::PoolErrorKind::QueueTimeout) {
                    ChatError err;
                    err.kind = ChatErrorKind::QueueTimeout;
                    err.waited_secs = pe.waited_secs;
                    err.cap = pe.cap;
                    err.backend = pe.backend;
                    err.model = pe.model;
                    auto elapsed_ms = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - queued_at)
                            .count());
                    async::log_debug("llm::client",
                                     "LLM turn terminated as error: " + err.format());
                    debug_log::log_llm_error(backend_url_, model_, elapsed_ms, err.format());
                    return {std::nullopt, std::move(err)};
                }
                if (pe.kind == orchestrator::pool::PoolErrorKind::Cancelled) {
                    auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - queued_at);
                    return {cancelled_while_queued(backend_url_, model_, waited), std::nullopt};
                }
                ChatError err;
                err.kind = ChatErrorKind::Transport;
                err.detail = "concurrency pool for " + pe.key + " was closed; this backend call cannot run";
                return {std::nullopt, std::move(err)};
            }
            if (queued_reported && deleg_agent.has_value()) {
                orchestrator::push_delegation_event(
                    orchestrator::DelegationEvent::running(*deleg_agent, deleg_task));
            }
            slot.session = std::move(*wait_res.permit);
        }
    }
    slot.announce_acquisition();

    // 3. Prepare normalized request once per attempt inside retry loop.
    std::size_t delivered_deltas = 0;

    auto try_once = [&](std::uint32_t /*attempt_num*/) -> net::RetryResult<StreamedReply, ChatError> {
        const std::string url = trim_trailing_slashes(backend_url_) + "/chat/completions";

        types::ChatRequest req_body = req;
        req_body.stream = true;
        if (req_body.model.empty()) {
            req_body.model = model_;
        }

        // Pre-send normalization: demote non-initial system messages to user and
        // ensure assistant messages have non-null content + valid JSON tool args.
        for (std::size_t idx = 0; idx < req_body.messages.size(); ++idx) {
            auto& msg = req_body.messages[idx];
            if (idx > 0 && msg.role == types::MsgRole::System) {
                std::string text = msg.content.value_or("");
                msg = types::Message::user(std::move(text));
                continue;
            }
            if (msg.role == types::MsgRole::Assistant) {
                if (!msg.content.has_value()) {
                    msg.content = "";
                }
                for (auto& tc : msg.tool_calls) {
                    tc.sanitize_arguments();
                }
            }
        }

        async::log_info("llm::client",
                        "Calling LLM backend at " + url + " (model: " + req_body.model +
                            ", messages: " + std::to_string(req_body.messages.size()) + ")");
        const std::size_t prompt_tokens = manager::count_tokens(req_body.messages);
        record_tokens_in(prompt_tokens);

        Json req_json = req_body.to_json();
        std::string req_payload = req_json.dump();
        debug_log::log_llm_request(url, req_body.model, req_json);

        std::vector<std::string> headers;
        headers.push_back("Content-Type: application/json");
        headers.push_back("Accept: text/event-stream");
        if (!auth_token_.empty()) {
            headers.push_back("Authorization: Bearer " + auth_token_);
        }

        net::HttpClientOptions http_opts;
        http_opts.connect_timeout = std::chrono::seconds(10);
        // Leave http_opts.total_timeout unset so libcurl never prematurely converts
        // the explicit overall/initial/stall watchdogs below into generic Transport
        // errors (matches Rust llm/client.rs where the HTTP client has no total timeout).

        const auto req_start = std::chrono::steady_clock::now();
        auto last_event_at = req_start;
        auto last_progress_log = req_start;
        std::size_t last_logged_chars = 0;
        bool got_first_event = false;
        bool saw_done = false;
        bool caller_aborted = false;
        std::optional<ChatErrorKind> watchdog_err;
        long http_status = 0;
        std::string err_body;

        ReadState read_state;
        net::SseParser sse_parser;

        auto is_cancelled = [&]() -> bool {
            if (cancel && cancel->is_cancelled()) return true;
            if (worker_tok.has_value() && worker_tok->is_cancelled()) return true;
            if (orchestrator::is_globally_cancelled()) return true;
            return false;
        };

        auto handle_event = [&](const net::SseEvent& ev) -> bool {
            got_first_event = true;
            last_event_at = std::chrono::steady_clock::now();
            auto mark = consume_sse_event(ev, read_state, on_delta, delivered_deltas);
            if (mark == ConsumeMark::Done) {
                saw_done = true;
                return false;
            }
            if (mark == ConsumeMark::Aborted) {
                caller_aborted = true;
                return false;
            }
            const std::size_t total_chars = read_state.content.size() + read_state.reasoning.size();
            const auto now = std::chrono::steady_clock::now();
            if (total_chars > 0 &&
                (now - last_progress_log >= std::chrono::seconds(5) ||
                 (total_chars >= last_logged_chars && total_chars - last_logged_chars >= 4000))) {
                const auto elapsed_ms = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - req_start).count());
                const std::size_t approx_toks = std::max<std::size_t>(total_chars / 4, 1);
                async::log_info("llm::client",
                                "LLM stream progress (" + req_body.model + ", elapsed " +
                                    std::to_string(elapsed_ms / 1000) + "s): ~" +
                                    std::to_string(approx_toks) + " tokens (" +
                                    std::to_string(read_state.reasoning.size()) +
                                    " reasoning chars, " +
                                    std::to_string(read_state.content.size()) + " content chars)");
                debug_log::log_llm_progress(url, req_body.model, elapsed_ms,
                                            read_state.reasoning.size(),
                                            read_state.content.size(), approx_toks);
                last_progress_log = now;
                last_logged_chars = total_chars;
            }
            return true;
        };

        net::HttpResult http_res = net::http_post_stream(
            url, headers, req_payload, http_opts,
            [&](const net::HttpResponseHead& head) -> bool {
                http_status = head.status_code;
                if (is_cancelled()) {
                    caller_aborted = true;
                    return false;
                }
                return true;
            },
            [&](std::string_view chunk) -> bool {
                if (http_status >= 400 || (http_status > 0 && http_status < 200)) {
                    err_body.append(chunk);
                    return true;
                }
                if (is_cancelled()) {
                    caller_aborted = true;
                    return false;
                }
                return sse_parser.feed(chunk, handle_event);
            },
            [&]() -> bool {
                const auto now = std::chrono::steady_clock::now();
                if (overall_timeout_secs_ > 0 &&
                    now - req_start >= std::chrono::seconds(overall_timeout_secs_)) {
                    watchdog_err = ChatErrorKind::ReadTimeout;
                    return false;
                }
                if (!got_first_event && initial_timeout_secs_ > 0 &&
                    now - req_start >= std::chrono::seconds(initial_timeout_secs_)) {
                    watchdog_err = ChatErrorKind::InitialTimeout;
                    return false;
                }
                if (got_first_event && stall_timeout_secs_ > 0 &&
                    now - last_event_at >= std::chrono::seconds(stall_timeout_secs_)) {
                    watchdog_err = ChatErrorKind::StallTimeout;
                    return false;
                }
                if (is_cancelled()) {
                    caller_aborted = true;
                    return false;
                }
                if (on_delta && !on_delta("")) {
                    caller_aborted = true;
                    return false;
                }
                return true;
            },
            wait_cancel);

        if (http_status == 0) {
            http_status = http_res.status_code;
        }

        // Check cancellation before response started.
        if ((caller_aborted || (http_res.aborted && !saw_done && !watchdog_err.has_value())) &&
            !got_first_event && delivered_deltas == 0) {
            return {cancelled_before_stream(url, req_body.model, req_start, delivered_deltas),
                    std::nullopt};
        }

        // Non-success HTTP status
        if (http_status > 0 && (http_status < 200 || http_status >= 300)) {
            const auto elapsed_ms = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - req_start)
                    .count());
            async::log_error("llm::client",
                             "LLM backend returned HTTP " + std::to_string(http_status) + ": " +
                                 err_body);
            debug_log::log_llm_error(url, req_body.model, elapsed_ms,
                                     "HTTP " + std::to_string(http_status) + ": " + err_body);
            ChatError err;
            err.kind = ChatErrorKind::HttpStatus;
            err.status = static_cast<std::uint16_t>(http_status);
            err.body = std::move(err_body);
            return {std::nullopt, std::move(err)};
        }

        // Flush trailing buffered SSE event on clean EOF.
        if (!saw_done && !caller_aborted && !watchdog_err.has_value() && http_res.ok_transport()) {
            (void)sse_parser.finish(handle_event);
        }

        if (read_state.in_reasoning) {
            read_state.in_reasoning = false;
            if (on_delta) (void)on_delta("</think>");
        }

        // Determine transport/watchdog error if any.
        std::optional<ChatError> read_err;
        if (watchdog_err.has_value()) {
            ChatError e;
            e.kind = *watchdog_err;
            if (*watchdog_err == ChatErrorKind::InitialTimeout) e.waited_secs = initial_timeout_secs_;
            else if (*watchdog_err == ChatErrorKind::StallTimeout) e.waited_secs = stall_timeout_secs_;
            else if (*watchdog_err == ChatErrorKind::ReadTimeout) e.waited_secs = overall_timeout_secs_;
            const auto elapsed_ms = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - req_start)
                    .count());
            debug_log::log_llm_error(url, req_body.model, elapsed_ms, e.format());
            read_err = std::move(e);
        } else if (!saw_done && !caller_aborted && !http_res.aborted) {
            if (http_res.timed_out) {
                ChatError e;
                e.kind = got_first_event ? ChatErrorKind::StallTimeout : ChatErrorKind::InitialTimeout;
                e.waited_secs = got_first_event ? stall_timeout_secs_ : initial_timeout_secs_;
                e.detail = http_res.transport_error;
                read_err = std::move(e);
            } else if (!http_res.transport_error.empty()) {
                const auto elapsed_ms = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - req_start)
                        .count());
                debug_log::log_llm_error(url, req_body.model, elapsed_ms, http_res.transport_error);
                ChatError e;
                e.kind = ChatErrorKind::Transport;
                e.detail = http_res.transport_error;
                read_err = std::move(e);
            }
        }

        // Classify terminal state.
        Terminal terminal = Terminal::from_cause(TerminalCause::StreamEnd, true);
        if (caller_aborted || (http_res.aborted && !saw_done && !watchdog_err.has_value())) {
            terminal = Terminal::from_cause(TerminalCause::CallerAbort, true);
        } else if (saw_done) {
            terminal = Terminal::from_cause(TerminalCause::Done, true);
        } else if (read_err.has_value()) {
            terminal = Terminal::from_cause(read_err->terminal_cause(), true);
        } else if (read_state.finish_reason.has_value()) {
            terminal = Terminal::from_cause(TerminalCause::FinishReason, true);
        }

        // Provider content_filter overrides provider-finished causes (even when [DONE] followed).
        const bool provider_finished = (terminal.cause == TerminalCause::StreamEnd ||
                                        terminal.cause == TerminalCause::Done ||
                                        terminal.cause == TerminalCause::FinishReason);
        if (provider_finished && read_state.finish_reason.has_value() &&
            is_content_filter_reason(*read_state.finish_reason)) {
            async::log_warn("llm::client",
                            "LLM backend reported finish_reason=" + *read_state.finish_reason +
                                " — the reply carries no usable answer; terminating as filtered "
                                "(never retried, never nudged)");
            terminal = Terminal::from_cause(TerminalCause::ContentFilter, true);
        }
        terminal.finish_reason = read_state.finish_reason;

        StreamedReply reply = finalize_reply(std::move(read_state), url, req_body.model, req_start,
                                             terminal, delivered_deltas);

        if (reply.outcome == ReplyOutcome::Filtered) {
            ChatError err;
            err.kind = ChatErrorKind::Filtered;
            err.finish_reason = reply.finish_reason.value_or("");
            err.partial_reply = std::move(reply);
            return {std::nullopt, std::move(err)};
        }

        if (read_err.has_value()) {
            if (delivered_deltas > 0) {
                async::log_warn("llm::client",
                                "LLM stream interrupted after " + std::to_string(delivered_deltas) +
                                    " deltas / " + std::to_string(reply.bytes) + " bytes: " +
                                    read_err->format() +
                                    "; a mid-stream retry of the same request is forbidden, "
                                    "terminating as truncated");
                ChatError interrupted;
                interrupted.kind = ChatErrorKind::Interrupted;
                interrupted.deltas = delivered_deltas;
                interrupted.bytes = reply.bytes;
                interrupted.detail = read_err->format();
                interrupted.partial_reply = std::move(reply);
                return {std::nullopt, std::move(interrupted)};
            }
            return {std::nullopt, std::move(*read_err)};
        }

        return {std::move(reply), std::nullopt};
    };

    auto retry_res = net::retry_with_backoff<StreamedReply, ChatError>(
        net::MAX_ATTEMPTS,
        retry_base_ms_,
        "LLM backend call",
        try_once,
        [](const ChatError& e) { return e.is_retryable(); },
        [](const ChatError& e) { return e.format(); },
        wait_cancel);

    if (retry_res.is_ok()) {
        orchestrator::pool::mark_backend_healthy(backend_url_);
        return {std::move(*retry_res.ok), std::nullopt};
    }

    ChatError err = std::move(*retry_res.err);
    if (err.kind == ChatErrorKind::Filtered) {
        orchestrator::pool::mark_backend_healthy(backend_url_);
        if (err.partial_reply.has_value()) {
            return {std::move(*err.partial_reply), std::nullopt};
        }
        return {std::nullopt, std::move(err)};
    }

    if (err.kind == ChatErrorKind::Interrupted) {
        orchestrator::pool::mark_backend_healthy(backend_url_);
        return {std::nullopt, std::move(err)};
    }

    if (err.kind == ChatErrorKind::Transport ||
        (err.kind == ChatErrorKind::HttpStatus && err.status >= 502 && err.status <= 504)) {
        orchestrator::pool::mark_backend_unhealthy(backend_url_);
    }
    async::log_debug("llm::client",
                     std::string("LLM turn terminated as ") +
                         std::string(reply_outcome_as_str(err.terminal_outcome())) + ": " +
                         err.format());
    return {std::nullopt, std::move(err)};
}

} // namespace marmel::llm

// SPDX-License-Identifier: AGPL-3.0-only
// Incremental Server-Sent Events (SSE) parser and 50ms poll-interval constants
// shared by the LLM chat client and MCP HTTP/SSE transport.
// Rust origin: src/net/sse.rs + eventsource-stream.
#pragma once

#include <chrono>
#include <functional>
#include <string>
#include <string_view>

namespace marmel::net {

inline constexpr std::chrono::milliseconds SSE_POLL_INTERVAL{50};

struct SseEvent {
    std::string event_type; // defaults to "message" when omitted
    std::string data;
    std::string id;
};

/// Incremental RFC/WHATWG Server-Sent Events parser.
/// Handles LF, CRLF, CR line endings, multi-line `data:` fields, comments (`:`),
/// and arbitrary chunk split boundaries.
class SseParser {
public:
    /// Feed incoming bytes. Invokes `on_event(ev)` for each complete event.
    /// If `on_event` returns false, stops immediately and returns false.
    bool feed(std::string_view chunk, const std::function<bool(const SseEvent&)>& on_event);

    /// Flush any trailing buffered event at stream EOF.
    bool finish(const std::function<bool(const SseEvent&)>& on_event);

    void reset();

private:
    bool process_line(std::string_view line, const std::function<bool(const SseEvent&)>& on_event);
    bool dispatch_event(const std::function<bool(const SseEvent&)>& on_event);

    std::string line_buf_;
    bool pending_cr_ = false;
    bool has_data_ = false;
    std::string cur_event_;
    std::string cur_data_;
    std::string cur_id_;
};

} // namespace marmel::net

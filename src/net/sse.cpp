// SPDX-License-Identifier: AGPL-3.0-only
// Incremental RFC/WHATWG Server-Sent Events (SSE) parser shared by the LLM
// chat client and MCP HTTP/SSE transport.
// Rust origin: src/net/sse.rs + eventsource-stream.

#include "marmel/net/sse.hpp"

namespace marmel::net {

void SseParser::reset() {
    line_buf_.clear();
    pending_cr_ = false;
    has_data_ = false;
    cur_event_.clear();
    cur_data_.clear();
    cur_id_.clear();
}

bool SseParser::dispatch_event(const std::function<bool(const SseEvent&)>& on_event) {
    if (!has_data_) {
        cur_event_.clear();
        return true;
    }
    SseEvent ev;
    ev.event_type = cur_event_.empty() ? "message" : std::move(cur_event_);
    ev.data = std::move(cur_data_);
    ev.id = cur_id_;

    cur_event_.clear();
    cur_data_.clear();
    has_data_ = false;

    if (on_event) {
        return on_event(ev);
    }
    return true;
}

bool SseParser::process_line(std::string_view line,
                             const std::function<bool(const SseEvent&)>& on_event) {
    if (line.empty()) {
        return dispatch_event(on_event);
    }
    // Comment line
    if (line.front() == ':') {
        return true;
    }

    std::string_view field;
    std::string_view value;
    std::size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
        field = line;
    } else {
        field = line.substr(0, colon);
        value = line.substr(colon + 1);
        if (!value.empty() && value.front() == ' ') {
            value.remove_prefix(1);
        }
    }

    if (field == "data") {
        if (has_data_) {
            cur_data_.push_back('\n');
        }
        cur_data_.append(value);
        has_data_ = true;
    } else if (field == "event") {
        cur_event_.assign(value);
    } else if (field == "id") {
        if (value.find('\0') == std::string_view::npos) {
            cur_id_.assign(value);
        }
    }
    // `retry:` and unknown fields are ignored per WHATWG SSE spec
    return true;
}

bool SseParser::feed(std::string_view chunk,
                     const std::function<bool(const SseEvent&)>& on_event) {
    for (char c : chunk) {
        if (pending_cr_) {
            pending_cr_ = false;
            if (c == '\n') {
                continue;
            }
        }
        if (c == '\r') {
            pending_cr_ = true;
            std::string line = std::move(line_buf_);
            line_buf_.clear();
            if (!process_line(line, on_event)) return false;
        } else if (c == '\n') {
            std::string line = std::move(line_buf_);
            line_buf_.clear();
            if (!process_line(line, on_event)) return false;
        } else {
            line_buf_.push_back(c);
        }
    }
    return true;
}

bool SseParser::finish(const std::function<bool(const SseEvent&)>& on_event) {
    if (!line_buf_.empty()) {
        std::string line = std::move(line_buf_);
        line_buf_.clear();
        if (!process_line(line, on_event)) return false;
    }
    return dispatch_event(on_event);
}

} // namespace marmel::net

// SPDX-License-Identifier: AGPL-3.0-only
// MCP Streamable HTTP + SSE transport for remote external MCP servers.
// Rust origin: src/mcp/http.rs.

#include "marmel/mcp/http.hpp"

#include <chrono>

#include "marmel/net/retry.hpp"
#include "marmel/net/sse.hpp"
#include "marmel/text_util.hpp"

namespace marmel::mcp {

net::HttpClientOptions http_client_options(std::chrono::milliseconds request_timeout) {
    net::HttpClientOptions opts;
    opts.connect_timeout = std::nullopt;
    opts.total_timeout = request_timeout;
    return opts;
}

bool is_retryable_status(long status_code) noexcept {
    return (status_code >= 500 && status_code < 600) ||
           status_code == 408 || status_code == 429;
}

HttpSseConnection::HttpSseConnection(std::string server_name,
                                     std::string endpoint,
                                     std::chrono::milliseconds request_timeout,
                                     std::uint64_t retry_base_ms,
                                     std::shared_ptr<std::atomic<bool>> cancel_flag)
    : server_name_(std::move(server_name)),
      endpoint_(std::move(endpoint)),
      request_timeout_(request_timeout),
      retry_base_ms_(retry_base_ms),
      cancel_flag_(std::move(cancel_flag)) {}

bool HttpSseConnection::is_cancelled() const noexcept {
    return cancel_flag_ && cancel_flag_->load(std::memory_order_acquire);
}

std::unique_ptr<HttpSseConnection> HttpSseConnection::connect(
    std::string_view server_name,
    const McpServerConfig& cfg,
    std::string* err_out,
    std::shared_ptr<std::atomic<bool>> cancel_flag) {
    if (!cfg.url.has_value() || cfg.url->empty()) {
        if (err_out) {
            *err_out = "missing `url` for HTTP MCP server '" + std::string(server_name) + "'";
        }
        return nullptr;
    }
    return establish(server_name, *cfg.url, cfg.request_timeout(), err_out, net::BACKOFF_BASE_MS,
                     std::move(cancel_flag));
}

std::unique_ptr<HttpSseConnection> HttpSseConnection::establish(
    std::string_view server_name,
    std::string_view endpoint,
    std::chrono::milliseconds request_timeout,
    std::string* err_out,
    std::uint64_t retry_base_ms,
    std::shared_ptr<std::atomic<bool>> cancel_flag) {
    std::unique_ptr<HttpSseConnection> conn(new HttpSseConnection(
        std::string(server_name), std::string(endpoint), request_timeout, retry_base_ms,
        std::move(cancel_flag)));
    auto init_res = protocol_initialize(*conn, err_out);
    if (!init_res) {
        return nullptr;
    }
    conn->instructions_ = std::move(*init_res);
    return conn;
}

std::optional<Json> HttpSseConnection::post_once(const JsonRpcRequest& request, McpError* err_out) {
    std::vector<std::string> headers = {
        "Content-Type: application/json",
        "Accept: application/json, text/event-stream",
    };
    if (session_id_.has_value() && !session_id_->empty()) {
        headers.push_back("Mcp-Session-Id: " + *session_id_);
    }

    std::string body = request.body();
    bool is_sse = false;
    long status_code = 0;
    std::string non_sse_body;

    net::SseParser sse_parser;
    bool saw_event = false;
    bool got_reply = false;
    bool sse_timed_out = false;
    bool non_sse_timed_out = false;
    bool cancelled = false;
    std::optional<Json> sse_result;
    std::optional<McpError> sse_rpc_err;
    const auto req_start = std::chrono::steady_clock::now();
    auto last_event_at = req_start;

    auto on_headers = [&](const net::HttpResponseHead& head) -> bool {
        status_code = head.status_code;
        if (auto it = head.headers.find("mcp-session-id"); it != head.headers.end() && !it->second.empty()) {
            session_id_ = it->second;
        }
        if (status_code >= 200 && status_code < 300) {
            if (auto it = head.headers.find("content-type"); it != head.headers.end()) {
                std::string ct = text_util::to_ascii_lower(it->second);
                if (ct.find("text/event-stream") != std::string::npos) {
                    is_sse = true;
                }
            }
        }
        last_event_at = std::chrono::steady_clock::now();
        return !is_cancelled();
    };

    auto handle_sse_event = [&](const net::SseEvent& ev) -> bool {
        saw_event = true;
        last_event_at = std::chrono::steady_clock::now();
        if (auto reply = decode_reply(ev.data, request.id)) {
            got_reply = true;
            McpError rpc_err;
            auto val = reply->into_mcp_result(server_name_, &rpc_err);
            if (val) {
                sse_result = std::move(*val);
            } else {
                sse_rpc_err = std::move(rpc_err);
            }
            return false; // Stop stream immediately once matching reply arrives
        }
        return true;
    };

    auto on_chunk = [&](std::string_view chunk) -> bool {
        if (is_sse) {
            if (!sse_parser.feed(chunk, handle_sse_event)) {
                return false;
            }
            return true;
        }
        non_sse_body.append(chunk);
        return true;
    };

    auto on_tick = [&]() -> bool {
        if (is_cancelled()) {
            cancelled = true;
            return false;
        }
        if (request_timeout_.count() > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (is_sse) {
                if (now - last_event_at >= request_timeout_) {
                    sse_timed_out = true;
                    return false;
                }
            } else if (now - req_start >= request_timeout_) {
                non_sse_timed_out = true;
                return false;
            }
        }
        return true;
    };

    // Never cap streaming POSTs with CURLOPT_TIMEOUT_MS: an active SSE stream
    // whose events arrive within request_timeout_ must stay alive indefinitely
    // past request_timeout_ wall time. Both per-event SSE timeouts and non-SSE
    // total timeouts are enforced deterministically by on_tick above.
    net::HttpClientOptions opts = http_client_options(request_timeout_);
    opts.total_timeout = std::nullopt;
    opts.connect_timeout = request_timeout_;
    net::HttpResult res = net::http_post_stream(
        endpoint_, headers, body, opts, on_headers, on_chunk, on_tick, nullptr);

    if (cancelled || is_cancelled()) {
        if (err_out) {
            McpError e;
            e.kind = McpErrorKind::Transport;
            e.server = server_name_;
            e.method = request.method;
            e.message = "MCP request cancelled during shutdown";
            *err_out = std::move(e);
        }
        return std::nullopt;
    }

    if (is_sse) {
        if (!got_reply) {
            (void)sse_parser.finish(handle_sse_event);
        }
        if (got_reply) {
            if (sse_result.has_value()) {
                return sse_result;
            }
            if (err_out && sse_rpc_err.has_value()) {
                *err_out = *sse_rpc_err;
            }
            return std::nullopt;
        }
        if (sse_timed_out || res.timed_out) {
            if (err_out) {
                McpError e;
                e.kind = McpErrorKind::SseTimeout;
                e.server = server_name_;
                e.method = request.method;
                e.saw_event = saw_event;
                *err_out = std::move(e);
            }
            return std::nullopt;
        }
        if (!res.transport_error.empty()) {
            if (err_out) {
                McpError e;
                e.kind = McpErrorKind::Sse;
                e.server = server_name_;
                e.method = request.method;
                e.message = res.transport_error;
                e.saw_event = saw_event;
                *err_out = std::move(e);
            }
            return std::nullopt;
        }
        if (err_out) {
            McpError e;
            e.kind = McpErrorKind::SseClosed;
            e.server = server_name_;
            e.method = request.method;
            e.saw_event = saw_event;
            *err_out = std::move(e);
        }
        return std::nullopt;
    }

    // Non-SSE response path
    if (non_sse_timed_out || res.timed_out || !res.transport_error.empty()) {
        if (err_out) {
            McpError e;
            e.kind = McpErrorKind::Transport;
            e.server = server_name_;
            e.method = request.method;
            e.message = (non_sse_timed_out || res.timed_out || res.transport_error.empty())
                            ? "request timed out"
                            : res.transport_error;
            *err_out = std::move(e);
        }
        return std::nullopt;
    }

    if (status_code == 0) status_code = res.status_code;
    if (status_code < 200 || status_code >= 300) {
        if (err_out) {
            McpError e;
            e.kind = McpErrorKind::HttpStatus;
            e.server = server_name_;
            e.method = request.method;
            e.http_status = status_code;
            e.message = non_sse_body;
            *err_out = std::move(e);
        }
        return std::nullopt;
    }

    std::string decode_err;
    auto parsed = decode_response(non_sse_body, &decode_err);
    if (!parsed) {
        if (err_out) {
            McpError e;
            e.kind = McpErrorKind::Decode;
            e.server = server_name_;
            e.method = request.method;
            e.message = decode_err;
            *err_out = std::move(e);
        }
        return std::nullopt;
    }
    return parsed->into_mcp_result(server_name_, err_out);
}

bool HttpSseConnection::send_notification_once(const JsonRpcNotification& notification,
                                               McpError* err_out) {
    std::vector<std::string> headers = {
        "Content-Type: application/json",
        "Accept: application/json, text/event-stream",
    };
    if (session_id_.has_value() && !session_id_->empty()) {
        headers.push_back("Mcp-Session-Id: " + *session_id_);
    }

    net::HttpResult res = net::http_post(
        endpoint_, headers, notification.body(), http_client_options(request_timeout_), nullptr);

    if (auto it = res.headers.find("mcp-session-id"); it != res.headers.end() && !it->second.empty()) {
        session_id_ = it->second;
    }

    if (res.timed_out || !res.transport_error.empty()) {
        if (err_out) {
            McpError e;
            e.kind = McpErrorKind::Transport;
            e.server = server_name_;
            e.method = notification.method;
            e.message = res.transport_error.empty() ? "request timed out" : res.transport_error;
            *err_out = std::move(e);
        }
        return false;
    }

    if (res.status_code < 200 || res.status_code >= 300) {
        if (err_out) {
            McpError e;
            e.kind = McpErrorKind::HttpStatus;
            e.server = server_name_;
            e.method = notification.method;
            e.http_status = res.status_code;
            e.message = res.body;
            *err_out = std::move(e);
        }
        return false;
    }
    return true;
}

std::optional<Json> HttpSseConnection::send_request(const JsonRpcRequest& request,
                                                    std::string* err_out) {
    std::string tag = "MCP call to '" + server_name_ + "' for '" + request.method + "'";
    auto res = net::retry_with_backoff<Json, McpError>(
        net::MAX_ATTEMPTS,
        retry_base_ms_,
        tag,
        [&](std::uint32_t) -> net::RetryResult<Json, McpError> {
            McpError err;
            auto val = post_once(request, &err);
            if (val) return {std::move(*val), std::nullopt};
            return {std::nullopt, std::move(err)};
        },
        [this](const McpError& e) { return !is_cancelled() && e.is_retryable(); },
        [](const McpError& e) { return e.format(); });
    if (res.is_ok()) return std::move(*res.ok);
    if (err_out && res.err) *err_out = res.err->format();
    return std::nullopt;
}

bool HttpSseConnection::send_notification(const JsonRpcNotification& notification,
                                          std::string* err_out) {
    std::string tag = "MCP notification to '" + server_name_ + "' for '" + notification.method + "'";
    auto res = net::retry_with_backoff<bool, McpError>(
        net::MAX_ATTEMPTS,
        retry_base_ms_,
        tag,
        [&](std::uint32_t) -> net::RetryResult<bool, McpError> {
            McpError err;
            if (send_notification_once(notification, &err)) {
                return {true, std::nullopt};
            }
            return {std::nullopt, std::move(err)};
        },
        [this](const McpError& e) { return !is_cancelled() && e.is_retryable(); },
        [](const McpError& e) { return e.format(); });
    if (res.is_ok()) return true;
    if (err_out && res.err) *err_out = res.err->format();
    return false;
}

std::optional<std::vector<McpTool>> HttpSseConnection::list_tools(std::string* err_out) {
    return protocol_list_tools(*this, err_out);
}

std::optional<std::string> HttpSseConnection::call_tool(std::string_view name,
                                                        const Json& arguments,
                                                        std::string* err_out) {
    return protocol_call_tool(*this, name, arguments, err_out);
}

void HttpSseConnection::shutdown() {}

} // namespace marmel::mcp

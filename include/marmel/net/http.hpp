// SPDX-License-Identifier: AGPL-3.0-only
// Shared libcurl HTTP client options, TLS trust-store guard probe, and request
// execution plumbing shared by LLM chat client and MCP HTTP/SSE transport.
// Rust origin: src/net/http.rs + TLS trust-store probe in src/llm/client.rs.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/async_util.hpp"

namespace marmel::net {

struct HttpClientOptions {
    std::optional<std::chrono::milliseconds> connect_timeout;
    std::optional<std::chrono::milliseconds> total_timeout;

    bool operator==(const HttpClientOptions& o) const = default;
};

struct HttpResponseHead {
    long status_code = 0;
    std::map<std::string, std::string> headers; // lowercased header names
};

struct HttpResult {
    long status_code = 0;
    std::map<std::string, std::string> headers;
    std::string body;
    std::string transport_error;
    bool timed_out = false;
    bool aborted = false;

    bool ok_transport() const noexcept { return transport_error.empty() && !aborted && !timed_out; }
};

struct TrustStoreProbeResult {
    bool available = true;
    std::string diagnostic;
};

/// Initialize libcurl global state once (thread-safe).
void init_curl_global();

/// Non-fatal startup probe verifying whether a usable TLS CA trust store exists
/// (mirroring commit 62cb756: reports missing trust store cleanly without crashing).
TrustStoreProbeResult probe_tls_trust_store();

/// Perform a blocking HTTP POST returning full body + headers.
HttpResult http_post(const std::string& url,
                     const std::vector<std::string>& headers,
                     const std::string& body,
                     const HttpClientOptions& opts,
                     const async::CancelToken* cancel = nullptr);

/// Perform a streaming HTTP POST invoking:
/// - `on_headers(head)`: called once response headers are complete; return false to abort.
/// - `on_chunk(chunk)`: called incrementally for each received body slice; return false to abort.
/// - `on_tick()`: called periodically (~50ms) via progress/xferinfo callback; return false to abort.
/// Supports real-time cancellation and idle/overall watchdogs via `on_tick` and `cancel`.
HttpResult http_post_stream(const std::string& url,
                            const std::vector<std::string>& headers,
                            const std::string& body,
                            const HttpClientOptions& opts,
                            std::function<bool(const HttpResponseHead&)> on_headers,
                            std::function<bool(std::string_view)> on_chunk,
                            std::function<bool()> on_tick = nullptr,
                            const async::CancelToken* cancel = nullptr);

} // namespace marmel::net

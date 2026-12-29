// SPDX-License-Identifier: AGPL-3.0-only
// Shared retry-with-linear-backoff policy consumed by LLM chat client and MCP
// HTTP/SSE transport.
// Rust origin: src/net/retry.rs.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "marmel/async_util.hpp"

namespace marmel::net {

inline constexpr std::uint32_t MAX_ATTEMPTS = 3;
inline constexpr std::uint64_t BACKOFF_BASE_MS = 1000;

template <typename T, typename E>
struct RetryResult {
    std::optional<T> ok;
    std::optional<E> err;
    bool is_ok() const noexcept { return ok.has_value(); }
};

/// Run `op(attempt)` up to `max_attempts` times, sleeping `base_ms * attempt`
/// between retryable failures (interruptible via optional `cancel`).
/// `is_retryable(err)` classifies transient vs terminal errors.
/// `format_err(err)` formats the error for structured logging.
template <typename T, typename E, typename Op, typename Pred, typename Fmt>
RetryResult<T, E> retry_with_backoff(std::uint32_t max_attempts,
                                     std::uint64_t base_ms,
                                     std::string_view tag,
                                     Op&& op,
                                     Pred&& is_retryable,
                                     Fmt&& format_err,
                                     const async::CancelToken* cancel = nullptr) {
    if (max_attempts == 0) max_attempts = 1;
    std::uint32_t attempt = 0;
    while (true) {
        ++attempt;
        auto res = op(attempt);
        if (res.is_ok()) {
            return res;
        }
        const E& err = *res.err;
        if (is_retryable(err) && attempt < max_attempts) {
            std::uint64_t ms = base_ms * static_cast<std::uint64_t>(attempt);
            async::log_warn("net::retry",
                            std::string(tag) + " attempt " + std::to_string(attempt) + "/" +
                                std::to_string(max_attempts) + " failed (" + format_err(err) +
                                "), retrying in " + std::to_string(ms) + "ms...");
            if (cancel) {
                if (cancel->wait_for(std::chrono::milliseconds(ms))) {
                    return res;
                }
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            }
        } else {
            async::log_error("net::retry",
                             std::string(tag) + " failed after " + std::to_string(attempt) +
                                 " attempts: " + format_err(err));
            return res;
        }
    }
}

} // namespace marmel::net

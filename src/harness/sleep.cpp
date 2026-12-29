// SPDX-License-Identifier: AGPL-3.0-only
// Interruptible sleep / wait tool handler. Duration parsing and clamping live
// exclusively in tool_args::sleep_duration_secs.
// Rust origin: src/harness/sleep.rs.

#include "marmel/harness/plan.hpp"

#include <chrono>
#include <string>
#include <thread>

#include "marmel/orchestrator/bus.hpp"
#include "marmel/tool_args.hpp"

namespace marmel::harness::sleep_tool {

namespace {

std::string sleep_reason_clause(const Json& args) {
    if (const Json* r = args.get("reason"); r && r->is_string()) {
        const std::string& reason = r->as_string();
        if (!reason.empty()) {
            return " (" + reason + ")";
        }
    }
    return {};
}

ToolResult sleep_completed(std::uint64_t secs, std::string_view reason_clause) {
    return ToolResult::ok("Slept for " + std::to_string(secs) + " seconds" +
                          std::string(reason_clause) + ".");
}

ToolResult sleep_cancelled_before_start() {
    return ToolResult::err("Sleep cancelled before starting.");
}

ToolResult sleep_interrupted() {
    return ToolResult::err("Sleep interrupted by cancellation signal.");
}

bool is_any_cancelled(const async::CancelToken* explicit_cancel,
                      const std::optional<async::CancelToken>& worker_tok) {
    if (explicit_cancel && explicit_cancel->is_cancelled()) return true;
    if (worker_tok.has_value() && worker_tok->is_cancelled()) return true;
    return orchestrator::is_globally_cancelled();
}

} // namespace

DispatchOutcome handle_sleep(const Json& args, const async::CancelToken* cancel) {
    const std::uint64_t secs = tool_args::sleep_duration_secs(args);
    const std::string reason_clause = sleep_reason_clause(args);
    const auto worker_tok = orchestrator::current_worker_token();

    if (is_any_cancelled(cancel, worker_tok)) {
        return {sleep_cancelled_before_start(), std::nullopt};
    }

    const auto start = std::chrono::steady_clock::now();
    const auto dur = std::chrono::seconds(secs);
    bool interrupted = false;

    while (std::chrono::steady_clock::now() - start < dur) {
        if (is_any_cancelled(cancel, worker_tok)) {
            interrupted = true;
            break;
        }
        const auto remaining = dur - (std::chrono::steady_clock::now() - start);
        const auto step = std::min<std::chrono::steady_clock::duration>(
            remaining, std::chrono::milliseconds(50));
        if (step <= std::chrono::steady_clock::duration::zero()) {
            break;
        }
        const auto step_ms =
            std::max<std::int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(step).count());
        if (cancel) {
            if (cancel->wait_for(std::chrono::milliseconds(step_ms))) {
                interrupted = true;
                break;
            }
        } else if (worker_tok.has_value()) {
            if (worker_tok->wait_for(std::chrono::milliseconds(step_ms))) {
                interrupted = true;
                break;
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
        }
    }

    if (!interrupted && is_any_cancelled(cancel, worker_tok)) {
        interrupted = true;
    }

    if (interrupted) {
        return {sleep_interrupted(), std::nullopt};
    }
    return {sleep_completed(secs, reason_clause), std::nullopt};
}

} // namespace marmel::harness::sleep_tool

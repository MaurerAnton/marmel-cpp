// SPDX-License-Identifier: AGPL-3.0-only
// Manager-level turn loop state machine: configurable turn hard cap, 600s idle
// watchdog, failure escalation budget, autonomous continuation, autonudge, and
// content_filter stop.
// Rust origin: src/manager/loop.rs + src/manager/mod.rs.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/harness/monitor.hpp"
#include "marmel/llm/client.hpp"
#include "marmel/llm/stream.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/manager/phase.hpp"

namespace marmel::manager {

inline constexpr std::size_t MAX_TURNS = 100;
inline constexpr std::uint64_t TURN_WATCHDOG_SECS = 600;
inline constexpr std::uint64_t TURN_HARD_CAP_SECS = config::DEFAULT_MANAGER_TURN_HARD_CAP_SECS;
inline constexpr std::uint32_t TASK_FAILURE_ESCALATION_THRESHOLD = 2;
inline constexpr std::size_t MAX_MANAGER_AUTONUDGES = 3;

/// True for pure read-only tools safe to fan out in parallel with delegate_task.
bool is_read_tool(std::string_view name) noexcept;

enum class DeadlineKind {
    Stalled,
    HardCap,
};

std::string_view deadline_label(DeadlineKind kind) noexcept;
std::string describe_deadline(DeadlineKind kind,
                              std::chrono::milliseconds idle_limit,
                              std::chrono::milliseconds hard_limit);

/// Per-turn wall-clock watchdog: hard cap evaluated before idle stall.
class TurnWatchdog {
public:
    TurnWatchdog(std::chrono::milliseconds idle_limit, std::chrono::milliseconds hard_limit);

    void rearm();
    void touch();
    void note_progress() { touch(); }

    std::optional<DeadlineKind> expired() const;
    std::chrono::milliseconds elapsed() const;
    std::chrono::milliseconds time_to_idle_limit() const;
    std::chrono::milliseconds time_to_hard_limit() const;

    std::chrono::milliseconds idle_limit() const noexcept { return idle_limit_; }
    std::chrono::milliseconds hard_limit() const noexcept { return hard_limit_; }

private:
    std::chrono::steady_clock::time_point started_;
    std::chrono::steady_clock::time_point last_progress_;
    std::chrono::milliseconds idle_limit_;
    std::chrono::milliseconds hard_limit_;
};

enum class FailureVerdict {
    Retry,
    Escalate,
    Refuse,
};

/// Per-session repeated-failure accounting keyed by task ID or tool signature.
class FailureBudget {
public:
    explicit FailureBudget(std::uint32_t threshold = TASK_FAILURE_ESCALATION_THRESHOLD)
        : threshold_(threshold == 0 ? 1 : threshold) {}

    FailureVerdict record_failure(std::string_view key);
    bool retry_allowed(std::string_view key) const;
    std::uint32_t count(std::string_view key) const;
    void reset(std::string_view key);
    void clear(std::string_view key) { reset(key); }
    void clear_all() { counts_.clear(); }
    std::uint32_t threshold() const noexcept { return threshold_; }

private:
    std::uint32_t threshold_ = TASK_FAILURE_ESCALATION_THRESHOLD;
    std::map<std::string, std::uint32_t, std::less<>> counts_;
};

enum class TurnStopReason {
    Completed,
    PlanComplete,
    Cancelled,
    ContentFilter,
    WatchdogTimeout,
    HardCapExceeded,
    Error,
};

struct ManagerTurnResult {
    TurnStopReason reason = TurnStopReason::Completed;
    std::string final_text;
    std::string detail;
    std::size_t iterations = 0;
    std::size_t tool_calls_executed = 0;
};

struct ManagerLoopOptions {
    std::uint64_t turn_hard_cap_secs = config::DEFAULT_MANAGER_TURN_HARD_CAP_SECS;
    std::uint64_t idle_watchdog_secs = TURN_WATCHDOG_SECS;
    std::size_t max_iterations = 200;
    std::function<void()> on_tool_result_commit;
    std::function<std::optional<std::string>()> poll_steer_injection;
};

/// Execute one autonomous Manager turn loop over `ctx` using `client`, `stream_cfg`,
/// `monitor`, `plan`, and `sink`.
ManagerTurnResult run_manager_turn(const llm::ChatClient& client,
                                   ContextEngine& ctx,
                                   const llm::StreamConfig& stream_cfg,
                                   harness::monitor::HarnessMonitor& monitor,
                                   const Plan& plan,
                                   llm::StreamSink& sink,
                                   const async::CancelToken& cancel,
                                   const ManagerLoopOptions& opts = {});

} // namespace marmel::manager

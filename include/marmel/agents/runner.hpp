// SPDX-License-Identifier: AGPL-3.0-only
// Specialist live runner, shared fix-loop turn driver, deliverable assembly,
// git worktree isolation helper, and validation revision loop.
// Rust origin: src/agents/runner/{mod,assembly,execution,fix_loop,formatting}.rs.
#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/harness/common.hpp"
#include "marmel/harness/monitor.hpp"
#include "marmel/llm/client.hpp"
#include "marmel/llm/stream.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/orchestrator/pool.hpp"
#include "marmel/types.hpp"

namespace marmel::agents::runner {

inline constexpr std::size_t MAX_FIX_LOOP_ROUNDS = 200;
inline constexpr std::size_t MAX_CONSECUTIVE_THINKING_NUDGES = 5;
inline constexpr std::size_t MAX_MALFORMED_TOOL_CALL_RETRIES = 5;
inline constexpr std::uint64_t FIX_LOOP_IDLE_LIMIT_SECS = 600;

/// Divide manager hard cap by 6 (floored at 60s when positive), matching upstream fix_loop.rs.
std::uint64_t resolve_fix_loop_hard_cap_secs(std::uint64_t manager_hard_cap_secs) noexcept;

struct FixLoopBounds {
    std::size_t max_rounds = MAX_FIX_LOOP_ROUNDS;
    std::uint64_t wall_clock_cap_secs = config::DEFAULT_MANAGER_TURN_HARD_CAP_SECS;
    std::uint64_t idle_limit_secs = FIX_LOOP_IDLE_LIMIT_SECS;
};

struct FixLoopResult {
    std::string final_text;
    std::vector<types::Message> messages;
    std::size_t turns = 0;
    std::size_t tools_executed_count = 0;
    bool aborted = false;
    bool content_filtered = false;
    bool verdict_recorded = false;
    std::optional<std::string> verdict_payload;
};

/// Assemble final deliverable text, enforcing mission-marker decoration and
/// revoking false completion markers when validation failed.
std::string assemble_final_deliverable(std::string_view raw_text,
                                       std::optional<std::string_view> task_id,
                                       bool validated_ok,
                                       std::optional<std::string_view> rejection_reason = std::nullopt);

/// Resolve specialist backend URL with spillover & worker lease.
std::pair<std::string, orchestrator::pool::WorkerLease> resolve_specialist_backend_with_lease(
    Agent agent,
    const config::Config& cfg,
    std::string& model_out,
    std::string& auth_token_out);

/// Resolve validator backend URL with spillover & worker lease.
std::pair<std::string, orchestrator::pool::WorkerLease> resolve_validator_backend_with_lease(
    Agent target_agent,
    const config::Config& cfg,
    std::string& model_out,
    std::string& auth_token_out);

/// Assemble OpenAI ToolDefs permitted for a specialist/validator run.
std::vector<types::ToolDef> assemble_tools(Agent agent,
                                           const std::vector<std::string>* explicit_allowlist,
                                           const config::Config& cfg);

/// Shared bounded agent turn loop (specialist implementation, revision, and validator passes).
FixLoopResult run_fix_loop(const llm::ChatClient& client,
                           manager::ContextEngine& ctx,
                           const llm::StreamConfig& stream_cfg,
                           const std::vector<types::ToolDef>& tools,
                           const harness::ToolCaller& caller,
                           std::string_view worker_key,
                           harness::monitor::HarnessMonitor& monitor,
                           llm::StreamSink& sink,
                           const async::CancelToken& token,
                           const FixLoopBounds& bounds,
                           bool stop_on_leave_verdict = false);

/// Execute a full specialist lifecycle (JIT blueprint + implementation loop +
/// automated validation & revision loop + deliverable assembly).
std::string run_specialist_live(Agent agent,
                                const IsolatedContext& ctx,
                                const async::CancelToken& token);

std::string run_specialist_llm(Agent agent,
                               const IsolatedContext& ctx,
                               const async::CancelToken& token);

} // namespace marmel::agents::runner

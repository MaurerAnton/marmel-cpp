// SPDX-License-Identifier: AGPL-3.0-only
// OrchestratorManager: fractal delegation coordinator, recursion depth limits,
// re-delegation guard, parallel delegation fan-out, and event queue.
// Rust origin: src/orchestrator/delegate.rs + delegation.rs.
#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/harness/common.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/registry.hpp"
#include "marmel/ui/events.hpp"

namespace marmel::orchestrator {

struct RuntimeOrchestrationConfig {
    std::size_t max_recursion_depth = config::DEFAULT_MAX_RECURSION_DEPTH;
    std::string manager_module = "src/orchestrator/mod.rs";
    std::map<std::string, std::vector<std::string>> specialists;

    static RuntimeOrchestrationConfig from_config(const config::Config& cfg);
};

enum class DelegationErrorKind {
    UnknownRole,
    RecursionLimitExceeded,
    TaskAlreadyCompleted,
    Cancelled,
    ExecutionFailed,
};

struct DelegationError {
    DelegationErrorKind kind = DelegationErrorKind::ExecutionFailed;
    std::string message;
};

struct DelegationResult {
    std::optional<agents::Deliverable> deliverable;
    std::optional<DelegationError> error;
    bool is_ok() const noexcept { return deliverable.has_value(); }
};

class OrchestratorManager {
public:
    explicit OrchestratorManager(const config::Config& cfg);
    OrchestratorManager();

    const SpecialistRegistry& registry() const noexcept { return registry_; }
    SpecialistRegistry& registry_mut() noexcept { return registry_; }
    const std::shared_ptr<harness::HarnessStats>& stats() const noexcept { return stats_; }
    const DelegationSinkPtr& event_sink() const noexcept { return event_sink_; }
    std::size_t max_recursion_depth() const noexcept { return orch_cfg_.max_recursion_depth; }

    /// Delegate one bounded task to a specialist subagent at recursion `depth`.
    DelegationResult delegate(const agents::DelegationRequest& req,
                              std::size_t depth = 0,
                              const async::CancelToken* cancel = nullptr,
                              const std::optional<manager::Plan>& plan_override = std::nullopt);

    /// Delegate multiple independent tasks in parallel (respecting concurrency pool).
    std::vector<DelegationResult> delegate_parallel(
        const std::vector<agents::DelegationRequest>& requests,
        std::size_t depth = 0,
        const async::CancelToken* cancel = nullptr,
        const std::optional<manager::Plan>& plan_override = std::nullopt);

    std::vector<DelegationEvent> drain_events();

private:
    RuntimeOrchestrationConfig orch_cfg_;
    SpecialistRegistry registry_;
    std::shared_ptr<harness::HarnessStats> stats_;
    DelegationSinkPtr event_sink_;
};

/// Process-global active OrchestratorManager hook used by `delegate_task` tool dispatch.
void set_global_orchestrator(std::shared_ptr<OrchestratorManager> mgr);
std::shared_ptr<OrchestratorManager> get_global_orchestrator();

/// Execute a `delegate_task` tool invocation from the Manager turn loop.
harness::DispatchOutcome handle_delegate_task_tool(const Json& args,
                                                   const async::CancelToken* cancel = nullptr);

} // namespace marmel::orchestrator

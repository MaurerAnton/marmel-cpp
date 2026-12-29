// SPDX-License-Identifier: AGPL-3.0-only
// Execution-plan tool handlers (create_plan, archive_current_plan, pause_execution,
// pause_subagent, resume_subagent) and interruptible sleep handler.
// Rust origin: src/harness/plan.rs + src/harness/sleep.rs.
#pragma once

#include <optional>
#include <string_view>

#include "marmel/async_util.hpp"
#include "marmel/harness/common.hpp"
#include "marmel/json.hpp"

namespace marmel::manager {
class Plan;
} // namespace marmel::manager

namespace marmel::harness::plan {

DispatchOutcome write_plan(std::string_view md,
                           const std::optional<manager::Plan>& custom_plan = std::nullopt);
DispatchOutcome archive_plan();
DispatchOutcome handle_pause_execution(const Json& args);
DispatchOutcome control_subagent(const Json& args, bool paused);

} // namespace marmel::harness::plan

namespace marmel::harness::sleep_tool {

DispatchOutcome handle_sleep(const Json& args, const async::CancelToken* cancel = nullptr);

} // namespace marmel::harness::sleep_tool

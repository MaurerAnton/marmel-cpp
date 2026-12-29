// SPDX-License-Identifier: AGPL-3.0-only
// Shared harness value types: ToolCaller, ToolError, and HarnessStats helpers.
// Rust origin: src/harness/common.rs.

#include "marmel/harness/common.hpp"

#include <string>
#include <string_view>

#include "marmel/agents/roles.hpp"
#include "marmel/json.hpp"

namespace marmel::harness {

namespace {

std::string_view agent_debug_name(agents::Agent a) noexcept {
    switch (a) {
        case agents::Agent::Coder: return "Coder";
        case agents::Agent::Researcher: return "Researcher";
        case agents::Agent::Debugger: return "Debugger";
        case agents::Agent::Validator: return "Validator";
        case agents::Agent::Generalist: return "Generalist";
        case agents::Agent::Planner: return "Planner";
    }
    return "Unknown";
}

} // namespace

std::string ToolCaller::role_name() const {
    switch (kind) {
        case ToolCallerKind::Manager:
            return "Manager";
        case ToolCallerKind::Specialist:
        case ToolCallerKind::SpecialistWithTools:
            if (specialist.has_value()) {
                return std::string(agents::agent_as_str(*specialist));
            }
            return "Specialist";
    }
    return "Manager";
}

std::string ToolCaller::describe() const {
    switch (kind) {
        case ToolCallerKind::Manager:
            return "Manager";
        case ToolCallerKind::Specialist: {
            std::string out = "Specialist(";
            if (specialist.has_value()) {
                out.append(agent_debug_name(*specialist));
            }
            out.push_back(')');
            return out;
        }
        case ToolCallerKind::SpecialistWithTools: {
            std::string out = "SpecialistWithTools(";
            if (specialist.has_value()) {
                out.append(agent_debug_name(*specialist));
            }
            out.append(", tools=[");
            for (std::size_t i = 0; i < explicit_allowed_tools.size(); ++i) {
                if (i > 0) out.append(", ");
                out.append(Json(explicit_allowed_tools[i]).dump());
            }
            out.append("])");
            return out;
        }
    }
    return "Manager";
}

std::string ToolError::message() const {
    switch (kind) {
        case ToolErrorKind::UnknownTool:
            return "unknown tool: " + tool;
        case ToolErrorKind::BadArguments:
            return "invalid arguments for " + tool + ": " + detail;
        case ToolErrorKind::Forbidden:
            return "tool `" + tool + "` is forbidden for caller `" + caller +
                   "` by orchestration policy";
        case ToolErrorKind::Execution:
            return detail;
    }
    return detail;
}

} // namespace marmel::harness

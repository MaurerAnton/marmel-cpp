// SPDX-License-Identifier: AGPL-3.0-only
// Shared harness value types: ToolInvocation, ToolResult, HarnessStats,
// ToolCaller, and ToolError.
// Rust origin: src/harness/common.rs.
#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/json.hpp"

namespace marmel::harness {

struct ToolInvocation {
    std::string name;
    Json arguments;
};

struct ToolResult {
    std::string content;
    bool is_error = false;

    static ToolResult ok(std::string content) {
        return ToolResult{std::move(content), false};
    }
    static ToolResult err(std::string content) {
        return ToolResult{std::move(content), true};
    }
};

struct HarnessStats {
    std::atomic<std::uint64_t> repetition_breaks{0};
    std::atomic<std::uint64_t> empty_prods{0};
    std::atomic<std::uint64_t> context_compactions{0};
    std::atomic<std::uint64_t> xml_tool_rescues{0};
    std::atomic<std::uint64_t> backend_retries{0};
    std::atomic<std::uint64_t> session_rebirths{0};
    std::atomic<std::uint64_t> steer_arbitrations{0};

    void record_compaction() noexcept { context_compactions.fetch_add(1, std::memory_order_relaxed); }
    void record_rebirth() noexcept { session_rebirths.fetch_add(1, std::memory_order_relaxed); }
    void record_repetition_break() noexcept { repetition_breaks.fetch_add(1, std::memory_order_relaxed); }
    void record_empty_prod() noexcept { empty_prods.fetch_add(1, std::memory_order_relaxed); }
    void record_xml_rescue() noexcept { xml_tool_rescues.fetch_add(1, std::memory_order_relaxed); }
    void record_backend_retry() noexcept { backend_retries.fetch_add(1, std::memory_order_relaxed); }
    void record_steer_arbitration() noexcept { steer_arbitrations.fetch_add(1, std::memory_order_relaxed); }
};

enum class ToolCallerKind {
    Manager,
    Specialist,
    SpecialistWithTools,
};

struct ToolCaller {
    ToolCallerKind kind = ToolCallerKind::Manager;
    std::optional<agents::Agent> specialist;
    std::vector<std::string> explicit_allowed_tools;

    static ToolCaller manager() { return ToolCaller{}; }
    static ToolCaller for_specialist(agents::Agent a) {
        ToolCaller c;
        c.kind = ToolCallerKind::Specialist;
        c.specialist = a;
        return c;
    }
    static ToolCaller for_specialist_with_tools(agents::Agent a, std::vector<std::string> tools) {
        ToolCaller c;
        c.kind = ToolCallerKind::SpecialistWithTools;
        c.specialist = a;
        c.explicit_allowed_tools = std::move(tools);
        return c;
    }

    std::string role_name() const;
    std::optional<agents::Agent> agent() const noexcept { return specialist; }
    const std::vector<std::string>* allowed_tools() const noexcept {
        return kind == ToolCallerKind::SpecialistWithTools ? &explicit_allowed_tools : nullptr;
    }
    std::string describe() const;
    bool operator==(const ToolCaller& o) const = default;
};

enum class ToolErrorKind {
    UnknownTool,
    BadArguments,
    Forbidden,
    Execution,
};

struct ToolError {
    ToolErrorKind kind = ToolErrorKind::Execution;
    std::string tool;
    std::string detail;
    std::string caller;

    static ToolError unknown_tool(std::string name) {
        return ToolError{ToolErrorKind::UnknownTool, std::move(name), {}, {}};
    }
    static ToolError bad_arguments(std::string tool_name, std::string detail_msg) {
        return ToolError{ToolErrorKind::BadArguments, std::move(tool_name), std::move(detail_msg), {}};
    }
    static ToolError forbidden(std::string tool_name, std::string caller_name) {
        return ToolError{ToolErrorKind::Forbidden, std::move(tool_name), {}, std::move(caller_name)};
    }
    static ToolError execution(std::string msg) {
        return ToolError{ToolErrorKind::Execution, {}, std::move(msg), {}};
    }

    std::string message() const;
};

struct DispatchOutcome {
    std::optional<ToolResult> ok;
    std::optional<ToolError> err;
    bool is_ok() const noexcept { return ok.has_value(); }
};

} // namespace marmel::harness

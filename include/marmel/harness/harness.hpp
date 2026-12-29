// SPDX-License-Identifier: AGPL-3.0-only
// Unified tool harness dispatcher: scoped workspace root, MCP dispatch gate,
// built-in vs MCP resolution, role/blueprint allowlists, and tool invocation.
// Rust origin: src/harness/mod.rs.
#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/harness/common.hpp"
#include "marmel/mcp/client.hpp"

namespace marmel::harness {

inline constexpr std::chrono::seconds MCP_READY_TIMEOUT{10};

struct McpToolRejection {
    std::string qualified_name;
    std::string reason;
    bool operator==(const McpToolRejection& o) const = default;
};

class McpDispatchGate {
public:
    static std::shared_ptr<McpDispatchGate> build(std::shared_ptr<mcp::McpManager> manager);

    const std::set<std::string>& allowed() const noexcept { return allowed_; }
    const std::vector<McpToolRejection>& rejected() const noexcept { return rejected_; }
    const std::shared_ptr<mcp::McpManager>& manager() const noexcept { return manager_; }

    /// Route `name` to MCP if policy allows (built-in names ALWAYS lose).
    bool allows_tool(std::string_view qualified_name) const;
    std::optional<std::string> call_tool(std::string_view qualified_name,
                                         const Json& arguments,
                                         std::string* err_out = nullptr) const;
    std::vector<mcp::McpTool> allowed_tools_for(const std::vector<std::string>& servers) const;
    std::optional<std::string> server_instructions(std::string_view server_name) const;

private:
    std::shared_ptr<mcp::McpManager> manager_;
    std::set<std::string> allowed_;
    std::vector<McpToolRejection> rejected_;
};

// Workspace root scoping (thread-local scope + global fallback)
void set_workspace_root(const std::filesystem::path& root);
std::filesystem::path get_workspace_root();

class ScopedWorkspaceRoot {
public:
    explicit ScopedWorkspaceRoot(const std::filesystem::path& root);
    ~ScopedWorkspaceRoot();
    ScopedWorkspaceRoot(const ScopedWorkspaceRoot&) = delete;
    ScopedWorkspaceRoot& operator=(const ScopedWorkspaceRoot&) = delete;

private:
    std::optional<std::filesystem::path> prev_;
};

// MCP Gate management (thread-local scope + global fallback)
std::vector<McpToolRejection> set_mcp_manager(std::shared_ptr<mcp::McpManager> manager);
void clear_mcp_manager();
std::shared_ptr<McpDispatchGate> current_mcp_gate();

class ScopedMcpGate {
public:
    explicit ScopedMcpGate(std::shared_ptr<McpDispatchGate> gate);
    ~ScopedMcpGate();
    ScopedMcpGate(const ScopedMcpGate&) = delete;
    ScopedMcpGate& operator=(const ScopedMcpGate&) = delete;

private:
    std::shared_ptr<McpDispatchGate> prev_;
};

std::vector<mcp::McpTool> allowed_mcp_tools(const std::vector<std::string>& servers);
std::optional<std::string> mcp_server_instructions(std::string_view server_name);

// Built-in vs MCP resolution & name policy
std::string normalize_tool_name(std::string_view name);
bool is_builtin_tool_name(std::string_view name);
bool resolves_to_builtin_handler(std::string_view name);
std::optional<std::string> mcp_registration_verdict(std::string_view server_name,
                                                    std::string_view raw_tool_name,
                                                    mcp::McpNameError* err_out = nullptr);

/// Check whether `caller` is permitted to invoke `tool_name` under policy & blueprint.
bool is_tool_allowed_for_caller(std::string_view tool_name, const ToolCaller& caller);

/// Dispatch tool invocation (unrestricted, Manager, or Specialist policy).
DispatchOutcome dispatch(const ToolInvocation& inv, const async::CancelToken* cancel = nullptr);
DispatchOutcome dispatch_manager(const ToolInvocation& inv, const async::CancelToken* cancel = nullptr);
DispatchOutcome dispatch_specialist(const ToolInvocation& inv,
                                    const ToolCaller& caller,
                                    const async::CancelToken* cancel = nullptr);

/// Output truncation cap (preserving structured `[read_file truncated]`, `[grep_search truncated]`,
/// `[glob truncated]` reports untouched).
std::string truncate_tool_output(std::string output, std::size_t max_chars = 16000);

} // namespace marmel::harness

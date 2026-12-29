// SPDX-License-Identifier: AGPL-3.0-only
// MCP Name Policy, Stdio transport, on-demand ServerSlot connection cache with
// idle reaper, McpRegistry, and McpManager.
// Rust origin: src/mcp/mod.rs + src/mcp/client.rs.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "marmel/config.hpp"
#include "marmel/json.hpp"
#include "marmel/mcp/http.hpp"
#include "marmel/mcp/protocol.hpp"

namespace marmel::mcp {

inline constexpr std::string_view NAME_SEPARATOR = "__";
inline constexpr std::size_t MAX_SERVER_NAME_LEN = 64;
inline constexpr std::size_t MAX_MCP_TOOL_NAME_LEN = 128;
inline constexpr std::chrono::seconds DEFAULT_MCP_IDLE_TIMEOUT{DEFAULT_MCP_IDLE_TIMEOUT_SECS};

// ── Name Policy ────────────────────────────────────────────────────────────

enum class ServerNameErrorKind { Empty, TooLong, ContainsSeparator, IllegalCharacter };
struct ServerNameError {
    ServerNameErrorKind kind = ServerNameErrorKind::Empty;
    std::size_t limit = MAX_SERVER_NAME_LEN;
    std::size_t length = 0;
    char32_t character = 0;
    std::string message() const;
    bool operator==(const ServerNameError& o) const = default;
};

enum class McpToolNameErrorKind { Empty, TooLong, ContainsSeparator, IllegalCharacter };
struct McpToolNameError {
    McpToolNameErrorKind kind = McpToolNameErrorKind::Empty;
    std::size_t limit = MAX_MCP_TOOL_NAME_LEN;
    std::size_t length = 0;
    char32_t character = 0;
    std::string message() const;
    bool operator==(const McpToolNameError& o) const = default;
};

enum class McpNameErrorKind { Server, Tool, BuiltInCollision };
struct McpNameError {
    McpNameErrorKind kind = McpNameErrorKind::Server;
    ServerNameError server_err;
    McpToolNameError tool_err;
    std::string qualified;
    std::string builtin;
    std::string message() const;
    bool operator==(const McpNameError& o) const = default;
};

std::optional<ServerNameError> validate_server_name(std::string_view name);
std::optional<McpToolNameError> validate_mcp_tool_name(std::string_view name);
std::string composed_name(std::string_view server_name, std::string_view raw_tool_name);
std::optional<std::pair<std::string_view, std::string_view>> split_composed_name(std::string_view name);
std::optional<McpNameError> validate_composed_registration(std::string_view server_name,
                                                           std::string_view raw_tool_name);

// ── Stdio MCP Connection ───────────────────────────────────────────────────

class StdioMcpConnection : public JsonRpcTransport {
public:
    static std::unique_ptr<StdioMcpConnection> spawn(
        std::string_view server_name,
        const McpServerConfig& cfg,
        std::string* err_out = nullptr,
        std::shared_ptr<std::atomic<bool>> cancel_flag = nullptr);

    static std::unique_ptr<StdioMcpConnection> spawn_with(
        std::string_view server_name,
        const McpServerConfig& cfg,
        std::chrono::milliseconds request_timeout,
        std::string* err_out = nullptr,
        std::shared_ptr<std::atomic<bool>> cancel_flag = nullptr);

    ~StdioMcpConnection() override;
    StdioMcpConnection(const StdioMcpConnection&) = delete;
    StdioMcpConnection& operator=(const StdioMcpConnection&) = delete;

    const std::string& server_name() const override { return server_name_; }
    RequestIds& request_ids() override { return request_ids_; }

    std::optional<Json> send_request(const JsonRpcRequest& request, std::string* err_out) override;
    bool send_notification(const JsonRpcNotification& notification, std::string* err_out) override;

    std::optional<std::vector<McpTool>> list_tools(std::string* err_out = nullptr);
    std::optional<std::string> call_tool(std::string_view name,
                                         const Json& arguments,
                                         std::string* err_out = nullptr);
    void shutdown();
    bool is_alive();

    const std::optional<std::string>& instructions() const noexcept { return instructions_; }
    std::chrono::milliseconds request_timeout() const noexcept { return request_timeout_; }

private:
    StdioMcpConnection(std::string server_name,
                       std::chrono::milliseconds request_timeout,
                       std::shared_ptr<std::atomic<bool>> cancel_flag = nullptr);

    std::string server_name_;
    int child_pid_ = -1;
    int stdin_fd_ = -1;
    int stdout_fd_ = -1;
    int stderr_fd_ = -1;
    bool reaped_ = true;
    std::string stdout_buf_;
    RequestIds request_ids_;
    std::chrono::milliseconds request_timeout_;
    std::atomic<bool> stop_stderr_{false};
    std::thread stderr_thread_;
    std::optional<std::string> instructions_;
    std::shared_ptr<std::atomic<bool>> cancel_flag_;
};

// ── Unified MCP Client & Mock Client ───────────────────────────────────────

class MockMcpConnection {
public:
    std::vector<std::string> called_names;
    std::vector<McpTool> mock_tools;
    std::string reply_text = "mock-result";
    std::mutex mu;
};

class McpClient {
public:
    static std::shared_ptr<McpClient> from_stdio(std::unique_ptr<StdioMcpConnection> conn);
    static std::shared_ptr<McpClient> from_http(std::unique_ptr<HttpSseConnection> conn);
    static std::shared_ptr<McpClient> from_mock(std::shared_ptr<MockMcpConnection> mock);

    std::optional<std::vector<McpTool>> list_tools(std::string* err_out = nullptr);
    std::optional<std::string> call_tool(std::string_view name,
                                         const Json& arguments,
                                         std::string* err_out = nullptr);
    void shutdown();
    bool is_dead();

private:
    enum class Kind { Stdio, HttpSse, Mock };
    Kind kind_ = Kind::Mock;
    std::mutex mu_;
    std::unique_ptr<StdioMcpConnection> stdio_;
    std::unique_ptr<HttpSseConnection> http_;
    std::shared_ptr<MockMcpConnection> mock_;
};

// ── On-demand ServerSlot & Idle Reaper ─────────────────────────────────────

class ServerSlot {
public:
    ServerSlot(std::string name, McpServerConfig config, std::shared_ptr<McpClient> client = nullptr);

    const std::string& name() const noexcept { return name_; }
    const McpServerConfig& config() const noexcept { return config_; }

    std::optional<std::chrono::milliseconds> effective_idle_timeout() const noexcept;
    std::chrono::milliseconds effective_request_timeout() const noexcept;

    bool is_connected();
    void disconnect();
    void touch();
    bool reap_if_idle();
    std::shared_ptr<McpClient> get_or_connect(std::string* err_out = nullptr);

private:
    std::string name_;
    McpServerConfig config_;
    std::mutex mu_;
    std::shared_ptr<McpClient> client_;
    std::chrono::steady_clock::time_point last_used_;
};

struct McpBootStatus {
    bool complete = false;
    std::size_t servers_total = 0;
    std::size_t servers_ready = 0;
    std::size_t servers_failed = 0;
    std::vector<std::string> errors;
};

class McpManager {
public:
    McpManager();
    ~McpManager();

    /// Boot all configured servers synchronously (discover tools, cache slots, start idle reaper).
    static std::shared_ptr<McpManager> boot(const std::map<std::string, McpServerConfig>& servers);

    /// Spawn asynchronous boot in background thread; tools become available as servers finish.
    static std::shared_ptr<McpManager> boot_async(const std::map<std::string, McpServerConfig>& servers);

    void wait_until_boot_complete() const;
    McpBootStatus boot_status() const;

    /// Register a mock/pre-connected server and its tools (test seam).
    void register_mock_server(std::string server_name,
                              std::shared_ptr<McpClient> client,
                              std::vector<McpTool> tools,
                              std::optional<std::string> instructions = std::nullopt);

    void set_server_instructions(std::string server_name, std::string instructions);
    std::optional<std::string> server_instructions(std::string_view server_name) const;

    bool has_tool(std::string_view qualified_name) const;
    std::vector<McpTool> all_tools() const;
    std::vector<McpTool> tools_for_servers(const std::vector<std::string>& allowed_servers) const;

    std::optional<std::string> call_tool(std::string_view qualified_name,
                                         const Json& arguments,
                                         std::string* err_out = nullptr);

    std::size_t reap_idle_connections();
    void shutdown();

private:
    struct BootControl {
        std::mutex mu;
        std::condition_variable cv;
        std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);
        bool done = false;
    };

    void start_reaper();
    struct PerServerBootRes {
        std::string name;
        bool skipped = false;
        std::shared_ptr<ServerSlot> slot;
        std::vector<McpTool> tools;
        std::optional<std::string> instructions;
        std::string error;
    };
    static std::vector<PerServerBootRes> run_server_boots(
        const std::map<std::string, McpServerConfig>& servers,
        std::shared_ptr<std::atomic<bool>> cancel_flag);
    void apply_boot_results(std::vector<PerServerBootRes> results,
                            const std::shared_ptr<std::atomic<bool>>& cancel_flag);
    void boot_servers_impl(const std::map<std::string, McpServerConfig>& servers,
                           std::shared_ptr<std::atomic<bool>> cancel_flag);
    static void boot_servers_async_entry(std::weak_ptr<McpManager> weak_mgr,
                                         std::shared_ptr<BootControl> ctrl,
                                         std::map<std::string, McpServerConfig> servers);

    mutable std::mutex mu_;
    mutable std::condition_variable boot_wait_cv_;
    std::map<std::string, std::shared_ptr<ServerSlot>> slots_;
    std::map<std::string, McpTool> tools_; // keyed by qualified_name
    std::map<std::string, std::string> instructions_;
    McpBootStatus status_;
    std::shared_ptr<BootControl> boot_ctrl_ = std::make_shared<BootControl>();
    std::mutex reaper_mu_;
    std::condition_variable reaper_cv_;
    std::atomic<bool> stop_reaper_{false};
    std::thread reaper_thread_;
    std::thread boot_thread_;
};

} // namespace marmel::mcp

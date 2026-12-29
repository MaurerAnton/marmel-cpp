// SPDX-License-Identifier: AGPL-3.0-only
// MCP Streamable HTTP + SSE transport for remote external MCP servers.
// Rust origin: src/mcp/http.rs.
#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/config.hpp"
#include "marmel/json.hpp"
#include "marmel/mcp/protocol.hpp"
#include "marmel/net/http.hpp"

namespace marmel::mcp {

inline constexpr std::chrono::seconds DEFAULT_MCP_REQUEST_TIMEOUT{DEFAULT_MCP_REQUEST_TIMEOUT_SECS};
inline constexpr std::chrono::seconds MCP_REQUEST_TIMEOUT = DEFAULT_MCP_REQUEST_TIMEOUT;

net::HttpClientOptions http_client_options(std::chrono::milliseconds request_timeout);
bool is_retryable_status(long status_code) noexcept;

class HttpSseConnection : public JsonRpcTransport {
public:
    static std::unique_ptr<HttpSseConnection> connect(
        std::string_view server_name,
        const McpServerConfig& cfg,
        std::string* err_out = nullptr,
        std::shared_ptr<std::atomic<bool>> cancel_flag = nullptr);

    static std::unique_ptr<HttpSseConnection> establish(
        std::string_view server_name,
        std::string_view endpoint,
        std::chrono::milliseconds request_timeout,
        std::string* err_out = nullptr,
        std::uint64_t retry_base_ms = 1000,
        std::shared_ptr<std::atomic<bool>> cancel_flag = nullptr);

    const std::string& server_name() const override { return server_name_; }
    RequestIds& request_ids() override { return request_ids_; }

    std::optional<Json> send_request(const JsonRpcRequest& request, std::string* err_out) override;
    bool send_notification(const JsonRpcNotification& notification, std::string* err_out) override;

    std::optional<std::vector<McpTool>> list_tools(std::string* err_out = nullptr);
    std::optional<std::string> call_tool(std::string_view name,
                                         const Json& arguments,
                                         std::string* err_out = nullptr);
    void shutdown();

    const std::optional<std::string>& instructions() const noexcept { return instructions_; }
    const std::optional<std::string>& session_id() const noexcept { return session_id_; }

private:
    HttpSseConnection(std::string server_name,
                      std::string endpoint,
                      std::chrono::milliseconds request_timeout,
                      std::uint64_t retry_base_ms,
                      std::shared_ptr<std::atomic<bool>> cancel_flag = nullptr);

    std::optional<Json> post_once(const JsonRpcRequest& request, McpError* err_out);
    bool send_notification_once(const JsonRpcNotification& notification, McpError* err_out);
    bool is_cancelled() const noexcept;

    std::string server_name_;
    std::string endpoint_;
    std::optional<std::string> session_id_;
    RequestIds request_ids_;
    std::chrono::milliseconds request_timeout_;
    std::uint64_t retry_base_ms_;
    std::optional<std::string> instructions_;
    std::shared_ptr<std::atomic<bool>> cancel_flag_;
};

} // namespace marmel::mcp

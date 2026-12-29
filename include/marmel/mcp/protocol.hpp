// SPDX-License-Identifier: AGPL-3.0-only
// Single MCP JSON-RPC 2.0 protocol layer shared by stdio and HTTP/SSE transports.
// Rust origin: src/mcp/protocol.rs.
#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/json.hpp"

namespace marmel::mcp {

inline constexpr std::string_view JSONRPC_VERSION = "2.0";
inline constexpr std::string_view MCP_PROTOCOL_VERSION = "2024-11-05";
inline constexpr std::string_view CLIENT_INFO_NAME = "marmel";
inline constexpr std::string_view CLIENT_INFO_VERSION = "1.0.0";

inline constexpr std::string_view METHOD_INITIALIZE = "initialize";
inline constexpr std::string_view METHOD_INITIALIZED = "notifications/initialized";
inline constexpr std::string_view METHOD_TOOLS_LIST = "tools/list";
inline constexpr std::string_view METHOD_TOOLS_CALL = "tools/call";

inline constexpr std::uint64_t HANDSHAKE_REQUEST_ID = 0;
inline constexpr std::uint64_t FIRST_REQUEST_ID = 1;

struct McpTool {
    std::string name;
    std::optional<std::string> description;
    Json input_schema = Json::object({{"type", "object"}});
    std::string server_name;

    std::string qualified_name() const { return server_name + "__" + name; }
    bool operator==(const McpTool& o) const = default;
};

enum class McpErrorKind {
    Transport,
    BodyRead,
    HttpStatus,
    SseTimeout,
    Sse,
    SseClosed,
    Decode,
    JsonRpc,
    Aborted,
    Encode,
    Protocol,
};

struct McpError {
    McpErrorKind kind = McpErrorKind::Protocol;
    std::string server;
    std::string method;
    long http_status = 0;
    std::int64_t rpc_code = 0;
    std::string message;
    std::optional<Json> data;
    bool saw_event = false;

    bool is_retryable() const noexcept;
    std::string format() const;
};

class RequestIds {
public:
    RequestIds() noexcept : next_(FIRST_REQUEST_ID) {}
    std::uint64_t next() noexcept { return next_.fetch_add(1, std::memory_order_seq_cst); }

private:
    std::atomic<std::uint64_t> next_;
};

struct JsonRpcRequest {
    std::string jsonrpc = std::string(JSONRPC_VERSION);
    std::uint64_t id = 0;
    std::string method;
    std::optional<Json> params;

    static JsonRpcRequest make(std::uint64_t id, std::string method, std::optional<Json> params = std::nullopt);
    static JsonRpcRequest initialize();
    static JsonRpcRequest tools_list(std::uint64_t id);
    static JsonRpcRequest tools_call(std::uint64_t id, std::string_view name, const Json& arguments);

    Json to_json() const;
    std::string body() const;
};

struct JsonRpcNotification {
    std::string jsonrpc = std::string(JSONRPC_VERSION);
    std::string method;
    std::optional<Json> params;

    static JsonRpcNotification make(std::string method, std::optional<Json> params = std::nullopt);
    static JsonRpcNotification initialized();

    Json to_json() const;
    std::string body() const;
};

struct JsonRpcErrorObj {
    std::int64_t code = 0;
    std::string message;
    std::optional<Json> data;
};

struct JsonRpcResponse {
    std::optional<Json> id;
    std::optional<Json> result;
    std::optional<JsonRpcErrorObj> error;

    bool id_matches(std::uint64_t expected_id) const;
    std::optional<Json> into_mcp_result(std::string_view server_name, McpError* err_out = nullptr) const;
};

std::optional<JsonRpcResponse> decode_response(std::string_view raw, std::string* err_out = nullptr);
std::optional<JsonRpcResponse> decode_reply(std::string_view raw, std::uint64_t expected_id);

Json initialize_params();
Json call_tool_params(std::string_view name, const Json& arguments);
std::vector<McpTool> parse_tools(const Json& result, std::string_view server_name);
std::optional<std::string> parse_initialize_instructions(const Json& result);

/// Render a `tools/call` result into text. Returns nullopt + error string if `isError: true`.
struct CallToolRender {
    bool is_error = false;
    std::string text;
};
CallToolRender render_call_tool_result(const Json& result);

/// Abstract transport seam shared by stdio and HTTP/SSE MCP connections.
class JsonRpcTransport {
public:
    virtual ~JsonRpcTransport() = default;
    virtual const std::string& server_name() const = 0;
    virtual RequestIds& request_ids() = 0;
    virtual std::optional<Json> send_request(const JsonRpcRequest& request, std::string* err_out) = 0;
    virtual bool send_notification(const JsonRpcNotification& notification, std::string* err_out) = 0;
};

/// Shared protocol operations built on JsonRpcTransport.
std::optional<std::optional<std::string>> protocol_initialize(JsonRpcTransport& transport, std::string* err_out);
std::optional<std::vector<McpTool>> protocol_list_tools(JsonRpcTransport& transport, std::string* err_out);
std::optional<std::string> protocol_call_tool(JsonRpcTransport& transport,
                                              std::string_view name,
                                              const Json& arguments,
                                              std::string* err_out);

} // namespace marmel::mcp

// SPDX-License-Identifier: AGPL-3.0-only
// Single MCP JSON-RPC 2.0 protocol layer shared by stdio and HTTP/SSE transports.
// Rust origin: src/mcp/protocol.rs.

#include "marmel/mcp/protocol.hpp"

#include <charconv>
#include <sstream>

#include "marmel/text_util.hpp"

namespace marmel::mcp {

bool McpError::is_retryable() const noexcept {
    switch (kind) {
        case McpErrorKind::Transport:
            return true;
        case McpErrorKind::BodyRead:
        case McpErrorKind::HttpStatus:
            return (http_status >= 500 && http_status < 600) ||
                   http_status == 408 || http_status == 429;
        case McpErrorKind::SseTimeout:
        case McpErrorKind::Sse:
        case McpErrorKind::SseClosed:
            return !saw_event;
        case McpErrorKind::Decode:
        case McpErrorKind::JsonRpc:
        case McpErrorKind::Aborted:
        case McpErrorKind::Encode:
        case McpErrorKind::Protocol:
            return false;
    }
    return false;
}

std::string McpError::format() const {
    switch (kind) {
        case McpErrorKind::Transport:
            return "HTTP request to MCP server '" + server + "' for '" + method +
                   "' failed: " + message;
        case McpErrorKind::BodyRead:
            return "failed to read body from '" + server + "' for '" + method +
                   "': " + message;
        case McpErrorKind::HttpStatus:
            return "HTTP " + std::to_string(http_status) + " from '" + server +
                   "' for '" + method + "': " + message;
        case McpErrorKind::SseTimeout:
            return "timeout waiting for SSE response from '" + server + "' for '" +
                   method + "'";
        case McpErrorKind::Sse:
            return "SSE error from '" + server + "' for '" + method + "': " + message;
        case McpErrorKind::SseClosed:
            return "SSE stream from '" + server + "' closed before response for '" +
                   method + "'";
        case McpErrorKind::Decode:
            return "invalid JSON-RPC response from '" + server + "' for '" + method +
                   "': " + message;
        case McpErrorKind::JsonRpc: {
            std::string out = "MCP error (" + std::to_string(rpc_code) + ") from '" +
                              server + "': " + message;
            if (data.has_value()) {
                out += " (data: " + data->dump() + ")";
            }
            return out;
        }
        case McpErrorKind::Aborted:
            return "MCP request to '" + server + "' for '" + method + "' aborted";
        case McpErrorKind::Encode:
        case McpErrorKind::Protocol:
            return message;
    }
    return message;
}

JsonRpcRequest JsonRpcRequest::make(std::uint64_t id,
                                    std::string method,
                                    std::optional<Json> params) {
    JsonRpcRequest r;
    r.jsonrpc = std::string(JSONRPC_VERSION);
    r.id = id;
    r.method = std::move(method);
    r.params = std::move(params);
    return r;
}

JsonRpcRequest JsonRpcRequest::initialize() {
    return make(HANDSHAKE_REQUEST_ID, std::string(METHOD_INITIALIZE), initialize_params());
}

JsonRpcRequest JsonRpcRequest::tools_list(std::uint64_t id) {
    return make(id, std::string(METHOD_TOOLS_LIST), std::nullopt);
}

JsonRpcRequest JsonRpcRequest::tools_call(std::uint64_t id,
                                          std::string_view name,
                                          const Json& arguments) {
    return make(id, std::string(METHOD_TOOLS_CALL), call_tool_params(name, arguments));
}

Json JsonRpcRequest::to_json() const {
    Json obj = Json::object({
        {"jsonrpc", jsonrpc},
        {"id", static_cast<unsigned long long>(id)},
        {"method", method},
    });
    if (params.has_value()) {
        obj["params"] = *params;
    }
    return obj;
}

std::string JsonRpcRequest::body() const {
    return to_json().dump();
}

JsonRpcNotification JsonRpcNotification::make(std::string method,
                                              std::optional<Json> params) {
    JsonRpcNotification n;
    n.jsonrpc = std::string(JSONRPC_VERSION);
    n.method = std::move(method);
    n.params = std::move(params);
    return n;
}

JsonRpcNotification JsonRpcNotification::initialized() {
    return make(std::string(METHOD_INITIALIZED), std::nullopt);
}

Json JsonRpcNotification::to_json() const {
    Json obj = Json::object({
        {"jsonrpc", jsonrpc},
        {"method", method},
    });
    if (params.has_value()) {
        obj["params"] = *params;
    }
    return obj;
}

std::string JsonRpcNotification::body() const {
    return to_json().dump();
}

bool JsonRpcResponse::id_matches(std::uint64_t expected_id) const {
    if (!id.has_value()) return false;
    if (auto u = id->as_u64_opt()) {
        return *u == expected_id;
    }
    if (auto s = id->as_str_opt()) {
        std::uint64_t parsed = 0;
        auto [ptr, ec] = std::from_chars(s->data(), s->data() + s->size(), parsed);
        return ec == std::errc() && ptr == s->data() + s->size() && parsed == expected_id;
    }
    return false;
}

std::optional<Json> JsonRpcResponse::into_mcp_result(std::string_view server_name,
                                                     McpError* err_out) const {
    if (error.has_value()) {
        if (err_out) {
            McpError e;
            e.kind = McpErrorKind::JsonRpc;
            e.server = std::string(server_name);
            e.rpc_code = error->code;
            e.message = error->message;
            e.data = error->data;
            *err_out = std::move(e);
        }
        return std::nullopt;
    }
    return result.value_or(Json(nullptr));
}

std::optional<JsonRpcResponse> decode_response(std::string_view raw, std::string* err_out) {
    auto parsed = Json::try_parse(raw, err_out);
    if (!parsed || !parsed->is_object()) {
        if (err_out && err_out->empty()) *err_out = "JSON-RPC response is not a JSON object";
        return std::nullopt;
    }
    JsonRpcResponse resp;
    if (const Json* idp = parsed->get("id")) {
        resp.id = *idp;
    }
    if (const Json* resp_val = parsed->get("result")) {
        resp.result = *resp_val;
    }
    if (const Json* errp = parsed->get("error"); errp && errp->is_object()) {
        JsonRpcErrorObj eo;
        eo.code = errp->value("code", Json(0)).as_i64(0);
        eo.message = errp->str_or("message", "");
        if (const Json* datap = errp->get("data")) {
            eo.data = *datap;
        }
        resp.error = std::move(eo);
    }
    return resp;
}

std::optional<JsonRpcResponse> decode_reply(std::string_view raw, std::uint64_t expected_id) {
    auto resp = decode_response(raw);
    if (!resp || !resp->id_matches(expected_id)) {
        return std::nullopt;
    }
    return resp;
}

Json initialize_params() {
    return Json::object({
        {"protocolVersion", std::string(MCP_PROTOCOL_VERSION)},
        {"capabilities", Json::object({{"tools", Json::object()}})},
        {"clientInfo", Json::object({
                           {"name", std::string(CLIENT_INFO_NAME)},
                           {"version", std::string(CLIENT_INFO_VERSION)},
                       })},
    });
}

Json call_tool_params(std::string_view name, const Json& arguments) {
    return Json::object({
        {"name", std::string(name)},
        {"arguments", arguments},
    });
}

std::vector<McpTool> parse_tools(const Json& result, std::string_view server_name) {
    std::vector<McpTool> tools;
    const Json* arr = result.get("tools");
    if (!arr || !arr->is_array()) return tools;

    for (const Json& t : arr->as_array()) {
        if (!t.is_object()) continue;
        const Json* name_p = t.get("name");
        if (!name_p || !name_p->is_string()) continue;
        McpTool tool;
        tool.name = name_p->as_string();
        if (const Json* desc_p = t.get("description"); desc_p && desc_p->is_string()) {
            tool.description = desc_p->as_string();
        }
        if (const Json* schema_p = t.get("inputSchema")) {
            tool.input_schema = *schema_p;
        } else {
            tool.input_schema = Json::object({{"type", "object"}});
        }
        tool.server_name = std::string(server_name);
        tools.push_back(std::move(tool));
    }
    return tools;
}

std::optional<std::string> parse_initialize_instructions(const Json& result) {
    const Json* inst = result.get("instructions");
    if (!inst || !inst->is_string()) return std::nullopt;
    std::string_view trimmed = text_util::trim(inst->as_string());
    if (trimmed.empty()) return std::nullopt;
    return std::string(trimmed);
}

CallToolRender render_call_tool_result(const Json& result) {
    std::string output;
    if (const Json* content_arr = result.get("content"); content_arr && content_arr->is_array()) {
        for (const Json& item : content_arr->as_array()) {
            if (const Json* text = item.get("text"); text && text->is_string()) {
                output.append(text->as_string());
            } else {
                output.append(item.dump());
            }
            output.push_back('\n');
        }
    } else if (const Json* text = result.get("text"); text && text->is_string()) {
        output.append(text->as_string());
    } else if (!result.is_null()) {
        output.append(result.dump());
    }

    bool is_error = false;
    if (const Json* err_flag = result.get("isError")) {
        is_error = err_flag->as_bool(false);
    }
    return CallToolRender{is_error, std::string(text_util::trim(output))};
}

std::optional<std::optional<std::string>> protocol_initialize(JsonRpcTransport& transport,
                                                              std::string* err_out) {
    auto init_req = JsonRpcRequest::initialize();
    auto res = transport.send_request(init_req, err_out);
    if (!res) return std::nullopt;
    auto notif = JsonRpcNotification::initialized();
    if (!transport.send_notification(notif, err_out)) {
        return std::nullopt;
    }
    return parse_initialize_instructions(*res);
}

std::optional<std::vector<McpTool>> protocol_list_tools(JsonRpcTransport& transport,
                                                        std::string* err_out) {
    auto req = JsonRpcRequest::tools_list(transport.request_ids().next());
    auto res = transport.send_request(req, err_out);
    if (!res) return std::nullopt;
    return parse_tools(*res, transport.server_name());
}

std::optional<std::string> protocol_call_tool(JsonRpcTransport& transport,
                                              std::string_view name,
                                              const Json& arguments,
                                              std::string* err_out) {
    auto req = JsonRpcRequest::tools_call(transport.request_ids().next(), name, arguments);
    auto res = transport.send_request(req, err_out);
    if (!res) return std::nullopt;
    auto rendered = render_call_tool_result(*res);
    if (rendered.is_error) {
        if (err_out) *err_out = rendered.text;
        return std::nullopt;
    }
    return rendered.text;
}

} // namespace marmel::mcp

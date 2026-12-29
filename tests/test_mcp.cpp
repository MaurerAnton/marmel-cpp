// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive unit & integration tests for MCP JSON-RPC 2.0 protocol,
// name policy, Streamable HTTP/SSE transport, POSIX stdio transport,
// ServerSlot idle reaping, and McpManager async/eager boot.

#include "common/mock_http_server.hpp"
#include "common/test_harness.hpp"
#include "common/test_scratch.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <thread>

#include "marmel/mcp/client.hpp"
#include "marmel/mcp/http.hpp"
#include "marmel/mcp/protocol.hpp"

using namespace marmel;
using namespace marmel::mcp;
using namespace marmel::test;

MARMEL_TEST(mcp_name_policy_validation) {
    ASSERT_FALSE(validate_server_name("kiwix").has_value());
    ASSERT_FALSE(validate_server_name("my-server_01").has_value());
    ASSERT_FALSE(validate_server_name(std::string(MAX_SERVER_NAME_LEN, 'a')).has_value());

    auto e_empty = validate_server_name("");
    ASSERT_TRUE(e_empty.has_value());
    ASSERT_EQ(e_empty->kind, ServerNameErrorKind::Empty);

    auto e_long = validate_server_name(std::string(MAX_SERVER_NAME_LEN + 1, 'a'));
    ASSERT_TRUE(e_long.has_value());
    ASSERT_EQ(e_long->kind, ServerNameErrorKind::TooLong);

    auto e_sep = validate_server_name("ter__minal");
    ASSERT_TRUE(e_sep.has_value());
    ASSERT_EQ(e_sep->kind, ServerNameErrorKind::ContainsSeparator);

    for (std::string_view bad : {"my.server", "../evil", "a/b", "a\\b", "my server"}) {
        auto e = validate_server_name(bad);
        ASSERT_TRUE(e.has_value());
        ASSERT_EQ(e->kind, ServerNameErrorKind::IllegalCharacter);
    }

    // Raw tool names permit '.' unlike server names
    ASSERT_FALSE(validate_mcp_tool_name("do.thing").has_value());
    ASSERT_FALSE(validate_mcp_tool_name("search_articles-v2").has_value());
    ASSERT_EQ(validate_mcp_tool_name("")->kind, McpToolNameErrorKind::Empty);
    ASSERT_EQ(validate_mcp_tool_name("do__thing")->kind, McpToolNameErrorKind::ContainsSeparator);
    ASSERT_EQ(validate_mcp_tool_name("do/thing")->kind, McpToolNameErrorKind::IllegalCharacter);
    ASSERT_EQ(validate_mcp_tool_name(std::string(MAX_MCP_TOOL_NAME_LEN + 1, 'x'))->kind,
              McpToolNameErrorKind::TooLong);

    // Split / compose exact inverse
    std::string q = composed_name("kiwix", "search.v1");
    ASSERT_EQ(q, "kiwix__search.v1");
    auto sp = split_composed_name(q);
    ASSERT_TRUE(sp.has_value());
    ASSERT_EQ(sp->first, "kiwix");
    ASSERT_EQ(sp->second, "search.v1");
    ASSERT_FALSE(split_composed_name("a__b__c").has_value());
    ASSERT_FALSE(split_composed_name("a.b__c").has_value());
    ASSERT_FALSE(split_composed_name("__c").has_value());

    // Built-in shadow prevention (both exact match and prefix reservation)
    auto col1 = validate_composed_registration("terminal", "run_command");
    ASSERT_TRUE(col1.has_value());
    ASSERT_EQ(col1->kind, McpNameErrorKind::BuiltInCollision);
    ASSERT_CONTAINS(col1->message(), "shadow built-in");

    auto col2 = validate_composed_registration("terminal", "custom_tool");
    ASSERT_TRUE(col2.has_value());
    ASSERT_EQ(col2->kind, McpNameErrorKind::BuiltInCollision);

    auto col3 = validate_composed_registration("pty", "spawn");
    ASSERT_TRUE(col3.has_value());
    ASSERT_EQ(col3->kind, McpNameErrorKind::BuiltInCollision);

    ASSERT_FALSE(validate_composed_registration("kiwix", "search").has_value());
}

MARMEL_TEST(mcp_protocol_envelopes_and_decoding) {
    auto init = JsonRpcRequest::initialize();
    ASSERT_EQ(init.id, HANDSHAKE_REQUEST_ID);
    ASSERT_EQ(init.method, std::string(METHOD_INITIALIZE));
    Json init_j = Json::parse(init.body());
    ASSERT_EQ(init_j["jsonrpc"].as_string(), "2.0");
    ASSERT_EQ(init_j["id"].as_u64(), 0ULL);
    ASSERT_EQ(init_j["params"]["protocolVersion"].as_string(), std::string(MCP_PROTOCOL_VERSION));

    auto notif = JsonRpcNotification::initialized();
    Json notif_j = Json::parse(notif.body());
    ASSERT_FALSE(notif_j.contains("id"));
    ASSERT_EQ(notif_j["method"].as_string(), std::string(METHOD_INITIALIZED));

    // Numeric and stringified IDs match; unrelated IDs are skipped
    ASSERT_TRUE(decode_reply(R"({"jsonrpc":"2.0","id":7,"result":{"ok":true}})", 7).has_value());
    ASSERT_TRUE(decode_reply(R"({"jsonrpc":"2.0","id":"7","result":{"ok":true}})", 7).has_value());
    ASSERT_FALSE(decode_reply(R"({"jsonrpc":"2.0","id":8,"result":{"ok":true}})", 7).has_value());
    ASSERT_FALSE(decode_reply(R"({"jsonrpc":"2.0","method":"notifications/progress"})", 7).has_value());

    // Error envelope conversion
    auto err_resp = decode_reply(
        R"({"jsonrpc":"2.0","id":3,"error":{"code":-32602,"message":"bad params","data":{"field":"q"}}})", 3);
    ASSERT_TRUE(err_resp.has_value());
    McpError mcp_err;
    ASSERT_FALSE(err_resp->into_mcp_result("srv", &mcp_err).has_value());
    ASSERT_EQ(mcp_err.kind, McpErrorKind::JsonRpc);
    ASSERT_EQ(mcp_err.rpc_code, -32602);
    ASSERT_FALSE(mcp_err.is_retryable());
    ASSERT_CONTAINS(mcp_err.format(), "bad params");

    // Tools & instructions & call_tool rendering
    Json tools_res = Json::parse(R"({
        "tools": [
            {"name": "search", "description": "Find docs", "inputSchema": {"type": "object", "properties": {"q": {"type": "string"}}}},
            {"name": "ping"}
        ]
    })");
    auto tools = parse_tools(tools_res, "docs");
    ASSERT_EQ(tools.size(), 2U);
    ASSERT_EQ(tools[0].qualified_name(), "docs__search");
    ASSERT_EQ(tools[1].qualified_name(), "docs__ping");
    ASSERT_EQ(tools[1].input_schema["type"].as_string(), "object");

    auto inst = parse_initialize_instructions(Json::object({{"instructions", "  Use search first  "}}));
    ASSERT_TRUE(inst.has_value());
    ASSERT_EQ(*inst, "Use search first");

    auto ok_render = render_call_tool_result(Json::parse(R"({"content":[{"type":"text","text":"hello"},{"type":"text","text":"world"}]})"));
    ASSERT_FALSE(ok_render.is_error);
    ASSERT_EQ(ok_render.text, "hello\nworld");

    auto err_render = render_call_tool_result(Json::parse(R"({"isError":true,"content":[{"type":"text","text":"boom"}]})"));
    ASSERT_TRUE(err_render.is_error);
    ASSERT_EQ(err_render.text, "boom");
}

MARMEL_TEST(mcp_http_json_session_and_retry) {
    std::atomic<int> call_attempts{0};
    MockHttpServer server([&](const HttpRequest& req) -> HttpResponse {
        Json body = Json::parse(req.body);
        std::string method = body.str_or("method", "");
        HttpResponse resp;
        resp.status = 200;
        resp.content_type = "application/json";

        if (method == "initialize") {
            resp.headers["Mcp-Session-Id"] = "sess-xyz-42";
            resp.body = R"({"jsonrpc":"2.0","id":0,"result":{"protocolVersion":"2024-11-05","instructions":"HTTP server guide","capabilities":{}}})";
            return resp;
        }
        if (method == "notifications/initialized") {
            resp.status = 202;
            resp.body = "";
            return resp;
        }
        // Verify Mcp-Session-Id echoed back
        auto sid = req.headers.find("mcp-session-id");
        if (sid == req.headers.end() || sid->second != "sess-xyz-42") {
            resp.status = 400;
            resp.body = "missing session header";
            return resp;
        }
        std::uint64_t id = body["id"].as_u64();
        if (method == "tools/list") {
            resp.body = Json::object({
                {"jsonrpc", "2.0"},
                {"id", static_cast<unsigned long long>(id)},
                {"result", Json::object({{"tools", Json::array({
                    Json::object({{"name", "lookup"}, {"description", "Lookup value"}})
                })}})}
            }).dump();
            return resp;
        }
        if (method == "tools/call") {
            int n = ++call_attempts;
            if (n == 1) {
                resp.status = 503;
                resp.body = "temporary overload";
                return resp;
            }
            resp.body = Json::object({
                {"jsonrpc", "2.0"},
                {"id", static_cast<unsigned long long>(id)},
                {"result", Json::object({{"content", Json::array({
                    Json::object({{"type", "text"}, {"text", "value=42"}})
                })}})}
            }).dump();
            return resp;
        }
        resp.status = 404;
        return resp;
    });

    std::string err;
    auto conn = HttpSseConnection::establish(
        "remote", server.base_url() + "/mcp", std::chrono::milliseconds(5000), &err, 10);
    ASSERT_TRUE(conn != nullptr);
    ASSERT_TRUE(conn->session_id().has_value());
    ASSERT_EQ(*conn->session_id(), "sess-xyz-42");
    ASSERT_TRUE(conn->instructions().has_value());
    ASSERT_EQ(*conn->instructions(), "HTTP server guide");

    auto tools = conn->list_tools(&err);
    ASSERT_TRUE(tools.has_value());
    ASSERT_EQ(tools->size(), 1U);
    ASSERT_EQ((*tools)[0].qualified_name(), "remote__lookup");

    auto out = conn->call_tool("lookup", Json::object({{"key", "answer"}}), &err);
    ASSERT_TRUE(out.has_value());
    ASSERT_EQ(*out, "value=42");
    ASSERT_EQ(call_attempts.load(), 2); // Retried 503 once and succeeded
}

MARMEL_TEST(mcp_http_sse_streaming_response) {
    MockHttpServer server([](const HttpRequest& req) -> HttpResponse {
        Json body = Json::parse(req.body);
        std::string method = body.str_or("method", "");
        HttpResponse resp;
        resp.status = 200;
        if (method == "notifications/initialized") {
            resp.status = 202;
            return resp;
        }
        std::uint64_t id = body["id"].as_u64();
        resp.content_type = "text/event-stream";
        if (method == "initialize") {
            resp.stream_chunks = {
                "event: message\ndata: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\"}\n\n",
                "event: message\ndata: {\"jsonrpc\":\"2.0\",\"id\":0,\"result\":{\"instructions\":\"SSE ready\"}}\n\n"
            };
            return resp;
        }
        if (method == "tools/call") {
            std::string reply = Json::object({
                {"jsonrpc", "2.0"},
                {"id", static_cast<unsigned long long>(id)},
                {"result", Json::object({{"content", Json::array({
                    Json::object({{"type", "text"}, {"text", "streamed-ok"}})
                })}})}
            }).dump();
            resp.stream_chunks = {
                ": keepalive comment\n\n",
                "data: {\"jsonrpc\":\"2.0\",\"id\":9999,\"result\":{}}\n\n",
                "data: " + reply + "\n\n"
            };
            return resp;
        }
        resp.status = 404;
        return resp;
    });

    std::string err;
    auto conn = HttpSseConnection::establish(
        "sse_srv", server.base_url() + "/mcp", std::chrono::milliseconds(5000), &err, 10);
    ASSERT_TRUE(conn != nullptr);
    ASSERT_TRUE(conn->instructions().has_value());
    ASSERT_EQ(*conn->instructions(), "SSE ready");

    auto res = conn->call_tool("echo", Json::object(), &err);
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(*res, "streamed-ok");
}

MARMEL_TEST(mcp_stdio_real_process_and_manager_lifecycle) {
    TempDir tmp("marmel_mcp_stdio");
    auto script_path = tmp.path() / "fake_mcp.py";
    {
        std::ofstream ofs(script_path);
        ofs << R"(import json, os, sys
for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    req = json.loads(line)
    method = req.get("method", "")
    rid = req.get("id")
    if method == "initialize":
        resp = {"jsonrpc": "2.0", "id": rid, "result": {
            "protocolVersion": "2024-11-05",
            "instructions": "Stdio helper " + os.environ.get("MCP_TAG", ""),
            "capabilities": {"tools": {}}
        }}
        sys.stdout.write(json.dumps(resp) + "\n")
        sys.stdout.flush()
    elif method == "tools/list":
        resp = {"jsonrpc": "2.0", "id": rid, "result": {"tools": [
            {"name": "echo", "description": "Echo input", "inputSchema": {"type": "object"}}
        ]}}
        sys.stdout.write(json.dumps(resp) + "\n")
        sys.stdout.flush()
    elif method == "tools/call":
        args = req.get("params", {}).get("arguments", {})
        resp = {"jsonrpc": "2.0", "id": rid, "result": {
            "content": [{"type": "text", "text": "echo:" + str(args.get("msg", ""))}]
        }}
        sys.stdout.write(json.dumps(resp) + "\n")
        sys.stdout.flush()
)";
    }

    McpServerConfig cfg;
    cfg.command = "python3";
    cfg.args = {script_path.string()};
    cfg.env["MCP_TAG"] = "v1";
    cfg.idle_timeout_secs = 60;
    cfg.request_timeout_secs = 10;

    std::map<std::string, McpServerConfig> servers;
    servers["helper"] = cfg;

    auto mgr = McpManager::boot_async(servers);
    mgr->wait_until_boot_complete();
    auto st = mgr->boot_status();
    ASSERT_TRUE(st.complete);
    ASSERT_EQ(st.servers_ready, 1U);
    ASSERT_EQ(st.servers_failed, 0U);

    ASSERT_TRUE(mgr->has_tool("helper__echo"));
    auto inst = mgr->server_instructions("helper");
    ASSERT_TRUE(inst.has_value());
    ASSERT_EQ(*inst, "Stdio helper v1");

    std::string err;
    auto call_res = mgr->call_tool("helper__echo", Json::object({{"msg", "hi-cpp"}}), &err);
    ASSERT_TRUE(call_res.has_value());
    ASSERT_EQ(*call_res, "echo:hi-cpp");

    mgr->shutdown();
}

MARMEL_TEST(mcp_mock_server_and_slot_on_demand) {
    auto mock = std::make_shared<MockMcpConnection>();
    mock->reply_text = "from-mock";
    McpTool t;
    t.name = "query";
    t.server_name = "kb";
    t.description = "Query KB";
    mock->mock_tools.push_back(t);

    auto mgr = std::make_shared<McpManager>();
    mgr->register_mock_server("kb", McpClient::from_mock(mock), {t}, "Use kb__query");

    ASSERT_TRUE(mgr->has_tool("kb__query"));
    ASSERT_EQ(mgr->tools_for_servers({"kb"}).size(), 1U);
    ASSERT_EQ(mgr->tools_for_servers({"other"}).size(), 0U);

    std::string err;
    auto out = mgr->call_tool("kb__query", Json::object({{"q", "test"}}), &err);
    ASSERT_TRUE(out.has_value());
    ASSERT_EQ(*out, "from-mock");
    ASSERT_EQ(mock->called_names.size(), 1U);
    ASSERT_EQ(mock->called_names[0], "query");
}

MARMEL_TEST(mcp_http_sse_per_event_timeout_survives_past_total_duration_and_stalls_cleanly) {
    // Part A: 4 chunks spaced 220ms apart (~880ms total) with request_timeout=550ms MUST SUCCEED
    // because curl no longer enforces CURLOPT_TIMEOUT_MS over active SSE streams.
    MockHttpServer active_srv([](const HttpRequest& req) -> HttpResponse {
        Json body = Json::parse(req.body);
        std::string method = body.str_or("method", "");
        HttpResponse resp;
        resp.status = 200;
        if (method == "notifications/initialized") {
            resp.status = 202;
            return resp;
        }
        std::uint64_t id = body["id"].as_u64();
        if (method == "initialize") {
            resp.content_type = "application/json";
            resp.body = R"({"jsonrpc":"2.0","id":0,"result":{"protocolVersion":"2024-11-05","capabilities":{}}})";
            return resp;
        }
        resp.content_type = "text/event-stream";
        resp.chunk_delay = std::chrono::milliseconds(220);
        std::string reply = Json::object({
            {"jsonrpc", "2.0"},
            {"id", static_cast<unsigned long long>(id)},
            {"result", Json::object({{"content", Json::array({
                Json::object({{"type", "text"}, {"text", "long-sse-survived"}})
            })}})}
        }).dump();
        resp.stream_chunks = {
            "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\",\"params\":{\"step\":1}}\n\n",
            "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\",\"params\":{\"step\":2}}\n\n",
            "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\",\"params\":{\"step\":3}}\n\n",
            "data: " + reply + "\n\n"
        };
        return resp;
    });

    std::string err;
    auto conn = HttpSseConnection::establish(
        "long_sse", active_srv.base_url() + "/mcp", std::chrono::milliseconds(550), &err, 10);
    ASSERT_TRUE(conn != nullptr);
    auto out = conn->call_tool("slow_ok", Json::object(), &err);
    ASSERT_TRUE(out.has_value());
    ASSERT_EQ(*out, "long-sse-survived");

    // Part B: Stalled SSE stream (silence 800ms > request_timeout 350ms) times out with SSE timeout error
    MockHttpServer stall_srv([](const HttpRequest& req) -> HttpResponse {
        Json body = Json::parse(req.body);
        std::string method = body.str_or("method", "");
        HttpResponse resp;
        resp.status = 200;
        if (method == "notifications/initialized") {
            resp.status = 202;
            return resp;
        }
        if (method == "initialize") {
            resp.content_type = "application/json";
            resp.body = R"({"jsonrpc":"2.0","id":0,"result":{"protocolVersion":"2024-11-05","capabilities":{}}})";
            return resp;
        }
        resp.content_type = "text/event-stream";
        // Delay well past both request_timeout (500ms) and libcurl's ~1s idle progress tick
        resp.chunk_delay = std::chrono::milliseconds(2200);
        resp.stream_chunks = {
            "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\"}\n\n"
        };
        return resp;
    });

    auto conn2 = HttpSseConnection::establish(
        "stall_sse", stall_srv.base_url() + "/mcp", std::chrono::milliseconds(500), &err, 5);
    ASSERT_TRUE(conn2 != nullptr);
    err.clear();
    auto stalled = conn2->call_tool("never_replies", Json::object(), &err);
    ASSERT_FALSE(stalled.has_value());
    ASSERT_CONTAINS(err, "timeout");
}

MARMEL_TEST(mcp_manager_bounded_shutdown_on_hung_stdio_boot_and_mixed_failure) {
    // 1. Hung stdio MCP server with 120s timeout MUST abort & shut down within <1500ms!
    McpServerConfig hung_cfg;
    hung_cfg.command = "python3";
    hung_cfg.args = {"-c", "import time; time.sleep(60)"};
    hung_cfg.request_timeout_secs = 120;

    std::map<std::string, McpServerConfig> hung_map;
    hung_map["hung_srv"] = hung_cfg;

    auto mgr = McpManager::boot_async(hung_map);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    const auto t0 = std::chrono::steady_clock::now();
    mgr->shutdown();
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
    ASSERT_TRUE(elapsed_ms < 1500);
    ASSERT_TRUE(mgr->boot_status().complete);

    // 2. Destructor without explicit shutdown() also unwinds cleanly without deadlocking
    const auto t1 = std::chrono::steady_clock::now();
    {
        auto mgr2 = McpManager::boot_async(hung_map);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    }
    const auto dtor_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t1)
                             .count();
    ASSERT_TRUE(dtor_ms < 1500);

    // 3. Invalid/nonexistent MCP server fails cleanly without terminating process
    McpServerConfig bad_cfg;
    bad_cfg.command = "/nonexistent/marmel_mcp_binary_404";
    bad_cfg.request_timeout_secs = 5;

    std::map<std::string, McpServerConfig> bad_map;
    bad_map["missing_srv"] = bad_cfg;
    auto mgr3 = McpManager::boot_async(bad_map);
    mgr3->wait_until_boot_complete();
    auto st3 = mgr3->boot_status();
    ASSERT_TRUE(st3.complete);
    ASSERT_EQ(st3.servers_failed, 1U);
    ASSERT_EQ(st3.servers_ready, 0U);
    ASSERT_EQ(st3.errors.size(), 1U);
    mgr3->shutdown();
}

MARMEL_TEST_MAIN()

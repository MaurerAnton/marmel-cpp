// SPDX-License-Identifier: AGPL-3.0-only
// Wire types for the OpenAI-compatible chat completions API and ToolDef schemas.
// Rust origin: src/types/wire.rs + src/types/tools.rs.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/json.hpp"

namespace marmel::types {

struct ToolFunction {
    std::string name;
    std::string arguments;

    bool operator==(const ToolFunction& o) const = default;
};

/// Ensure tool arguments are valid JSON so OpenAI-compatible backends never reject
/// conversation history with HTTP 400. Returns (sanitized_json_str, is_malformed).
std::pair<std::string, bool> ensure_valid_json_arguments(std::string_view raw);

struct ToolCall {
    std::string id;
    std::string kind = "function";
    ToolFunction function;

    static ToolCall make(std::string id, std::string name, std::string arguments);
    void sanitize_arguments();
    bool is_malformed() const;

    Json to_json() const;
    static ToolCall from_json(const Json& j);

    bool operator==(const ToolCall& o) const = default;
};

enum class MsgRole {
    System,
    User,
    Assistant,
    Tool,
};

struct Message {
    MsgRole role = MsgRole::User;
    std::optional<std::string> content;
    std::optional<std::string> reasoning_content;
    std::vector<ToolCall> tool_calls;
    std::string tool_call_id;

    static Message system(std::string text);
    static Message user(std::string text);
    static Message assistant(std::optional<std::string> text,
                             std::optional<std::string> reasoning = std::nullopt,
                             std::vector<ToolCall> calls = {});
    static Message tool(std::string call_id, std::string text);

    std::string_view role_str() const noexcept;
    std::optional<std::string_view> content_ref() const noexcept;
    std::optional<std::string_view> reasoning_ref() const noexcept;

    Json to_json() const;
    static Message from_json(const Json& j);

    bool operator==(const Message& o) const = default;
};

struct ToolFunctionDef {
    std::string name;
    std::string description;
    Json parameters;

    Json to_json() const;
};

struct ToolDef {
    std::string kind = "function";
    ToolFunctionDef function;

    Json to_json() const;

    static ToolDef delegate_task(const std::vector<std::string>& roles);
    static ToolDef create_plan();
    static ToolDef read_file();
    static ToolDef write_file();
    static ToolDef replace();
    static ToolDef run_command();
    static ToolDef grep_search();
    static ToolDef glob();
    static ToolDef rebirth();
    static ToolDef archive_current_plan();
    static ToolDef pause_subagent();
    static ToolDef resume_subagent();
    static ToolDef pty_spawn();
    static ToolDef pty_write();
    static ToolDef pty_read();
    static ToolDef pty_close();
    static ToolDef pty_list();
    static ToolDef leave_verdict();
    static ToolDef sleep();
    static ToolDef reply_to_arbitrator();

    static Json minify_json_schema(const Json& value);
    static ToolDef from_mcp(std::string_view qualified_name,
                            std::optional<std::string_view> description,
                            const Json& input_schema);

    static std::vector<ToolDef> default_tools();
    static std::vector<ToolDef> manager_tools();
};

struct ChatRequest {
    std::string model;
    std::vector<Message> messages;
    std::optional<float> temperature;
    std::optional<float> top_p;
    std::optional<float> frequency_penalty;
    std::optional<float> presence_penalty;
    std::optional<bool> stream;
    std::optional<bool> enable_thinking;
    std::optional<std::string> reasoning_effort;
    std::optional<std::vector<ToolDef>> tools;

    Json to_json() const;
};

struct ChunkToolFunction {
    std::optional<std::string> name;
    std::optional<std::string> arguments;
};

struct ChunkToolCall {
    std::size_t index = 0;
    std::optional<std::string> id;
    std::optional<ChunkToolFunction> function;
};

struct ChunkDelta {
    std::optional<std::string> content;
    std::optional<std::string> reasoning_content;
    std::optional<std::vector<ChunkToolCall>> tool_calls;
};

struct ChunkChoice {
    ChunkDelta delta;
    std::optional<std::string> finish_reason;
};

struct ChatChunk {
    std::optional<std::string> id;
    std::vector<ChunkChoice> choices;

    static std::optional<ChatChunk> from_json(const Json& j);
};

} // namespace marmel::types

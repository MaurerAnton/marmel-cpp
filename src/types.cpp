// SPDX-License-Identifier: AGPL-3.0-only
// Wire types for the OpenAI-compatible chat completions API and ToolDef schemas.
// Rust origin: src/types/wire.rs + src/types/tools.rs.

#include "marmel/types.hpp"

#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"

namespace marmel::types {

namespace {

std::vector<std::string> default_role_names() {
    return {"coder", "researcher", "debugger", "validator", "generalist", "planner"};
}

ToolDef make_subagent_control_tool(std::string_view name, std::string_view description) {
    ToolDef def;
    def.kind = "function";
    def.function.name = std::string(name);
    def.function.description = std::string(description);
    def.function.parameters = Json::object({
        {"type", "object"},
        {"properties", Json::object({
            {"worker_key", Json::object({
                {"type", "string"},
                {"description", "Exact live subagent registry key; no role names, task-only IDs, or wildcards."}
            })}
        })},
        {"required", Json::array({"worker_key"})}
    });
    return def;
}

} // namespace

std::pair<std::string, bool> ensure_valid_json_arguments(std::string_view raw) {
    std::string_view trimmed = text_util::trim(raw);
    if (trimmed.empty()) {
        return {"{}", false};
    }
    auto parsed = Json::try_parse(trimmed);
    if (!parsed) {
        Json fallback = Json::object({
            {"_error", "malformed_arguments"},
            {"_raw", std::string(raw)},
        });
        return {fallback.dump(), true};
    }
    if (parsed->is_object()) {
        if (const Json* ep = parsed->get("_error");
            ep && ep->is_string() && ep->as_string() == "malformed_arguments") {
            return {std::string(trimmed), true};
        }
        return {std::string(trimmed), false};
    }
    Json wrapped = Json::object({{"_raw_value", *parsed}});
    return {wrapped.dump(), false};
}

ToolCall ToolCall::make(std::string id, std::string name, std::string arguments) {
    // Note: preserve raw arguments as supplied so tests & callers can inspect
    // malformed arguments before calling sanitize_arguments(), while wire callers
    // sanitize via sanitize_arguments().
    ToolCall tc;
    tc.id = std::move(id);
    tc.kind = "function";
    tc.function.name = std::move(name);
    tc.function.arguments = std::move(arguments);
    return tc;
}

void ToolCall::sanitize_arguments() {
    auto [valid_args, _] = ensure_valid_json_arguments(function.arguments);
    function.arguments = std::move(valid_args);
}

bool ToolCall::is_malformed() const {
    auto parsed = Json::try_parse(function.arguments);
    if (!parsed || !parsed->is_object()) return true;
    const Json* ep = parsed->get("_error");
    return ep && ep->is_string() && ep->as_string() == "malformed_arguments";
}

Json ToolCall::to_json() const {
    return Json::object({
        {"id", id},
        {"type", kind.empty() ? "function" : kind},
        {"function", Json::object({
            {"name", function.name},
            {"arguments", function.arguments},
        })},
    });
}

ToolCall ToolCall::from_json(const Json& j) {
    ToolCall tc;
    tc.id = j.str_or("id", "");
    tc.kind = j.str_or("type", "function");
    if (tc.kind.empty()) tc.kind = "function";
    if (const Json* fn = j.get("function"); fn && fn->is_object()) {
        tc.function.name = fn->str_or("name", "");
        tc.function.arguments = fn->str_or("arguments", "{}");
    }
    return tc;
}

Message Message::system(std::string text) {
    Message m;
    m.role = MsgRole::System;
    m.content = std::move(text);
    return m;
}

Message Message::user(std::string text) {
    Message m;
    m.role = MsgRole::User;
    m.content = std::move(text);
    return m;
}

Message Message::assistant(std::optional<std::string> text,
                           std::optional<std::string> reasoning,
                           std::vector<ToolCall> calls) {
    Message m;
    m.role = MsgRole::Assistant;
    m.content = std::move(text);
    m.reasoning_content = std::move(reasoning);
    m.tool_calls = std::move(calls);
    return m;
}

Message Message::tool(std::string call_id, std::string text) {
    Message m;
    m.role = MsgRole::Tool;
    m.tool_call_id = std::move(call_id);
    m.content = std::move(text);
    return m;
}

std::string_view Message::role_str() const noexcept {
    switch (role) {
        case MsgRole::System: return "system";
        case MsgRole::User: return "user";
        case MsgRole::Assistant: return "assistant";
        case MsgRole::Tool: return "tool";
    }
    return "user";
}

std::optional<std::string_view> Message::content_ref() const noexcept {
    if (!content.has_value()) return std::nullopt;
    return std::string_view(*content);
}

std::optional<std::string_view> Message::reasoning_ref() const noexcept {
    if (role != MsgRole::Assistant || !reasoning_content.has_value()) return std::nullopt;
    return std::string_view(*reasoning_content);
}

Json Message::to_json() const {
    switch (role) {
        case MsgRole::System:
            return Json::object({
                {"role", "system"},
                {"content", content.value_or("")},
            });
        case MsgRole::User:
            return Json::object({
                {"role", "user"},
                {"content", content.value_or("")},
            });
        case MsgRole::Assistant: {
            // Wire serializer writes None as "" (mirroring serialize_assistant_content in wire.rs).
            Json obj = Json::object({
                {"role", "assistant"},
                {"content", content.value_or("")},
            });
            if (reasoning_content.has_value()) {
                obj["reasoning_content"] = *reasoning_content;
            }
            if (!tool_calls.empty()) {
                Json::Array arr;
                arr.reserve(tool_calls.size());
                for (const auto& tc : tool_calls) arr.push_back(tc.to_json());
                obj["tool_calls"] = Json(std::move(arr));
            }
            return obj;
        }
        case MsgRole::Tool:
            return Json::object({
                {"role", "tool"},
                {"tool_call_id", tool_call_id},
                {"content", content.value_or("")},
            });
    }
    return Json::object();
}

Message Message::from_json(const Json& j) {
    std::string r = j.str_or("role", "user");
    if (r == "system") {
        return Message::system(j.str_or("content", ""));
    }
    if (r == "tool") {
        return Message::tool(j.str_or("tool_call_id", ""), j.str_or("content", ""));
    }
    if (r == "assistant") {
        std::optional<std::string> cont;
        if (const Json* cp = j.get("content"); cp && cp->is_string()) {
            cont = cp->as_string();
        }
        std::optional<std::string> reas;
        if (const Json* rp = j.get("reasoning_content"); rp && rp->is_string()) {
            reas = rp->as_string();
        }
        std::vector<ToolCall> tcs;
        if (const Json* tcp = j.get("tool_calls"); tcp && tcp->is_array()) {
            for (const auto& item : tcp->as_array()) {
                tcs.push_back(ToolCall::from_json(item));
            }
        }
        return Message::assistant(std::move(cont), std::move(reas), std::move(tcs));
    }
    return Message::user(j.str_or("content", ""));
}

Json ToolFunctionDef::to_json() const {
    return Json::object({
        {"name", name},
        {"description", description},
        {"parameters", parameters},
    });
}

Json ToolDef::to_json() const {
    return Json::object({
        {"type", kind.empty() ? "function" : kind},
        {"function", function.to_json()},
    });
}

ToolDef ToolDef::delegate_task(const std::vector<std::string>& roles) {
    Json::Array role_arr;
    for (const auto& r : roles) role_arr.emplace_back(r);
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_DELEGATE_TASK),
            "Dispatch a bounded unit of domain work to a specialist subagent. The subagent receives only the brief and the supplied snippets, never the full conversation history.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"agent_name", Json::object({
                        {"type", "string"},
                        {"description", "Specialist role to dispatch the work to."},
                        {"enum", Json(std::move(role_arr))}
                    })},
                    {"prompt", Json::object({
                        {"type", "string"},
                        {"description", "Self-contained task brief in English, scoped to the selected specialist's domain."}
                    })},
                    {"snippets", Json::object({
                        {"type", "array"},
                        {"items", Json::object({{"type", "string"}})},
                        {"description", "Bounded list of relevant excerpts or file paths passed to the subagent as its isolated context."}
                    })},
                    {"task_id", Json::object({
                        {"type", "string"},
                        {"description", "Mandatory execution_plan.md task id (e.g. 't-001') that this delegation satisfies, enabling automatic check-off on success."}
                    })},
                    {"image_urls", Json::object({
                        {"type", "array"},
                        {"items", Json::object({{"type", "string"}})},
                        {"description", "Optional image references for multimodal specialists."}
                    })},
                    {"audio_urls", Json::object({
                        {"type", "array"},
                        {"items", Json::object({{"type", "string"}})},
                        {"description", "Optional audio references for audio specialists."}
                    })}
                })},
                {"required", Json::array({"agent_name", "prompt", "task_id"})}
            })
        }
    };
}

ToolDef ToolDef::create_plan() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_CREATE_PLAN),
            "Write or overwrite the workspace execution plan in .marmel/execution_plan.md.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"plan_markdown", Json::object({
                        {"type", "string"},
                        {"description", "Markdown formatted plan. MUST start with the top-level `# Execution Plan` heading, followed by `- [ ] [t-xxx]` tasks. Optional (validate) or (no-validate) directive immediately before the (role) hint, e.g. - [ ] [t-001] Research library X (no-validate) (researcher)."}
                    })}
                })},
                {"required", Json::array({"plan_markdown"})}
            })
        }
    };
}

ToolDef ToolDef::read_file() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_READ_FILE),
            "Read paginated UTF-8 text from a file by character offset and limit. A hard 262 144-byte read ceiling caps what is ever loaded from disk: for a larger file the returned text is the loaded head followed by a `[read_file truncated] ... truncated: true` report carrying file_bytes, read_cap_bytes, bytes_read, loaded_characters, showing_characters and next_offset. That report is never chopped by the generic tool-output limit — re-run with offset=<next_offset> (limit max 8000) to keep walking the loaded head, and use grep_search or glob to locate content past the ceiling.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"path", Json::object({{"type", "string"}, {"description", "Relative path to the file."}})},
                    {"offset", Json::object({{"type", "integer"}, {"description", "Starting character index (0-based, default: 0)."}})},
                    {"limit", Json::object({{"type", "integer"}, {"description", "Maximum number of characters to read (default: 4000, min: 2000, max: 8000). Values below 2000 are clamped to 2000."}})}
                })},
                {"required", Json::array({"path"})}
            })
        }
    };
}

ToolDef ToolDef::write_file() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_WRITE_FILE),
            "Create a new file or completely overwrite an existing file.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"path", Json::object({{"type", "string"}, {"description", "Relative path to the file."}})},
                    {"content", Json::object({{"type", "string"}, {"description", "Full file content to write."}})}
                })},
                {"required", Json::array({"path", "content"})}
            })
        }
    };
}

ToolDef ToolDef::replace() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_REPLACE),
            "Replace text in a file, atomically. Default mode='exact' requires one unique literal match and supports multiline blocks. Optional mode='regex' treats old_str as a Rust regex, requires a positive expected_matches count, and replaces all matches only if that count agrees. Regex new_str supports ${1}/${name} capture references and $$ for a literal dollar sign; use (?m) for multiline anchors and (?s) for dot matching newlines. Invalid patterns or count mismatches leave the file unchanged.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"path", Json::object({{"type", "string"}, {"description", "Relative path to the file."}})},
                    {"old_str", Json::object({{"type", "string"}, {"description", "Exact text block, or Rust regex pattern when mode='regex'."}})},
                    {"new_str", Json::object({{"type", "string"}, {"description", "Replacement text; regex mode expands ${1}/${name} captures and $$ escapes a dollar sign."}})},
                    {"mode", Json::object({{"type", "string"}, {"enum", Json::array({"exact", "regex"})}, {"description", "Default: exact. Use regex for structured replacements across multiple occurrences."}})},
                    {"expected_matches", Json::object({{"type", "integer"}, {"minimum", 1}, {"description", "Required only in regex mode: exact number of matches expected before any write."}})}
                })},
                {"required", Json::array({"path", "old_str", "new_str"})}
            })
        }
    };
}

ToolDef ToolDef::run_command() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_RUN_COMMAND),
            "Execute builds, tests, programs, and Git operations inside a dedicated PTY with timeout and process-group isolation. Use read_file, grep_search, and glob for workspace file inspection; use replace and write_file for edits. Do not inspect or edit workspace files through shell commands, redirection, or ad-hoc scripts (sed, awk, Python, Perl). Standard formatters and build/code-generation tools are permitted for their normal purpose. For animations, TUIs, interactive programs, or servers, pass a short timeout_seconds (e.g. 3) to prevent indefinite blocking.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"command", Json::object({{"type", "string"}, {"description", "The shell command to execute."}})},
                    {"timeout_seconds", Json::object({{"type", "integer"}, {"description", "Optional timeout in seconds (default: 60, max: 300)."}})}
                })},
                {"required", Json::array({"command"})}
            })
        }
    };
}

ToolDef ToolDef::grep_search() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_GREP_SEARCH),
            "Search for a regex pattern across workspace files honoring .gitignore.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"pattern", Json::object({{"type", "string"}, {"description", "Regex pattern to search."}})},
                    {"path", Json::object({{"type", "string"}, {"description", "Subdirectory to restrict search."}})},
                    {"max_results", Json::object({{"type", "integer"}, {"description", "Maximum match count (default: 100)."}})}
                })},
                {"required", Json::array({"pattern"})}
            })
        }
    };
}

ToolDef ToolDef::glob() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_GLOB),
            "Find files matching a glob pattern.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"pattern", Json::object({{"type", "string"}, {"description", "Glob pattern (e.g. '**/*.cpp')."}})}
                })},
                {"required", Json::array({"pattern"})}
            })
        }
    };
}

ToolDef ToolDef::rebirth() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_REBIRTH),
            "Compact conversation history into a structured checkpoint summary to preserve context budget. CRITICAL: Your summary MUST record all pertinent state in detail so you can seamlessly continue without starting over—including active file paths, exact line numbers or byte offsets reached (e.g. when reading files with offset/limit in `read_file`), intermediate discoveries, variables, and immediate next actions.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"summary", Json::object({{"type", "string"}, {"description", "Comprehensive structured checkpoint."}})}
                })},
                {"required", Json::array({"summary"})}
            })
        }
    };
}

ToolDef ToolDef::archive_current_plan() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_ARCHIVE_PLAN),
            "Archive the current execution plan to `.marmel/archive/` once all tasks have been completed.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object()}
            })
        }
    };
}

ToolDef ToolDef::pause_subagent() {
    return make_subagent_control_tool(
        tool_names::TOOL_PAUSE_SUBAGENT,
        "Request a cooperative pause of exactly one live subagent by its registry key from 'Address This Worker With'. Preserves its task and context; never pauses the Manager or arbitrator. An in-flight tool may finish before pausing. Use resume_subagent to continue the task.");
}

ToolDef ToolDef::resume_subagent() {
    return make_subagent_control_tool(
        tool_names::TOOL_RESUME_SUBAGENT,
        "Resume exactly one live subagent previously paused with pause_subagent. Use its registry key from 'Address This Worker With'. Does not redelegate or restart the task.");
}

ToolDef ToolDef::pty_spawn() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_PTY_SPAWN),
            "Spawn an interactive persistent PTY terminal session (e.g. for gdb, interactive shells, or long-running commands).",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"id", Json::object({{"type", "string"}, {"description", "Unique session identifier (e.g. 'dbg-1')."}})},
                    {"command", Json::object({{"type", "string"}, {"description", "Command to run interactively."}})},
                    {"rows", Json::object({{"type", "integer"}, {"description", "Terminal rows (default: 24)."}})},
                    {"cols", Json::object({{"type", "integer"}, {"description", "Terminal columns (default: 80)."}})}
                })},
                {"required", Json::array({"id", "command"})}
            })
        }
    };
}

ToolDef ToolDef::pty_write() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_PTY_WRITE),
            "Send input text or commands to an active interactive PTY session.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"id", Json::object({{"type", "string"}, {"description", "Session identifier."}})},
                    {"input", Json::object({{"type", "string"}, {"description", "Text or command string to write."}})},
                    {"wait_ms", Json::object({{"type", "integer"}, {"description", "Milliseconds to wait for output (default: 300)."}})}
                })},
                {"required", Json::array({"id", "input"})}
            })
        }
    };
}

ToolDef ToolDef::pty_read() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_PTY_READ),
            "Read unread buffer output from an active interactive PTY session.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"id", Json::object({{"type", "string"}, {"description", "Session identifier."}})},
                    {"wait_ms", Json::object({{"type", "integer"}, {"description", "Milliseconds to wait before reading (default: 0)."}})}
                })},
                {"required", Json::array({"id"})}
            })
        }
    };
}

ToolDef ToolDef::pty_close() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_PTY_CLOSE),
            "Close an active interactive PTY session and kill its process group.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"id", Json::object({{"type", "string"}, {"description", "Session identifier."}})}
                })},
                {"required", Json::array({"id"})}
            })
        }
    };
}

ToolDef ToolDef::pty_list() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_PTY_LIST),
            "List all active interactive PTY sessions. Each session is reported as a JSON object with keys: session_id, pid, is_alive, idle_seconds, retained_bytes, total_bytes_read, dropped_bytes, truncated, child_reaped, child_exit_status.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object()}
            })
        }
    };
}

ToolDef ToolDef::leave_verdict() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_LEAVE_VERDICT),
            "Record the final verification verdict for this task. You must call this tool to finish validation.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"verdict", Json::object({{"type", "string"}, {"enum", Json::array({"APPROVED", "REJECTED"})}, {"description", "The validation verdict."}})},
                    {"comments", Json::object({{"type", "string"}, {"description", "Mandatory feedback/critique."}})}
                })},
                {"required", Json::array({"verdict", "comments"})}
            })
        }
    };
}

ToolDef ToolDef::sleep() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_SLEEP),
            "Pause execution for a specified number of seconds before being invoked again.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"seconds", Json::object({{"type", "integer"}, {"description", "Number of seconds to sleep (e.g. 5, 10, 30)."}})},
                    {"reason", Json::object({{"type", "string"}, {"description", "Optional short explanation of what is being waited for."}})}
                })},
                {"required", Json::array({"seconds"})}
            })
        }
    };
}

ToolDef ToolDef::reply_to_arbitrator() {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(tool_names::TOOL_REPLY_TO_ARBITRATOR),
            "Send your final response or clarification back to the arbitrator for a specific steering notice. Each notice accepts only ONE reply.",
            Json::object({
                {"type", "object"},
                {"properties", Json::object({
                    {"notice_id", Json::object({{"type", "string"}, {"description", "The exact id of the steering notice you are answering (e.g. 'notice-1')."}})},
                    {"message", Json::object({{"type", "string"}, {"description", "Your response, clarification, or explanation for the arbitrator."}})}
                })},
                {"required", Json::array({"notice_id", "message"})}
            })
        }
    };
}

Json ToolDef::minify_json_schema(const Json& value) {
    if (value.is_object()) {
        Json::Object cleaned;
        for (const auto& [k, v] : value.as_object()) {
            if (k == "$schema" || k == "$id" || k == "title") continue;
            if ((k == "$defs" || k == "definitions") && v.is_object() && v.empty()) continue;
            cleaned[k] = minify_json_schema(v);
        }
        if (cleaned.empty()) {
            return Json::object({{"type", "object"}});
        }
        return Json(std::move(cleaned));
    }
    if (value.is_array()) {
        Json::Array arr;
        arr.reserve(value.size());
        for (const auto& item : value.as_array()) {
            arr.push_back(minify_json_schema(item));
        }
        return Json(std::move(arr));
    }
    return value;
}

ToolDef ToolDef::from_mcp(std::string_view qualified_name,
                          std::optional<std::string_view> description,
                          const Json& input_schema) {
    return ToolDef{
        "function",
        ToolFunctionDef{
            std::string(qualified_name),
            description.has_value() ? std::string(*description) : std::string(),
            minify_json_schema(input_schema),
        }
    };
}

std::vector<ToolDef> ToolDef::default_tools() {
    auto roles = default_role_names();
    return {
        delegate_task(roles),
        create_plan(),
        archive_current_plan(),
        read_file(),
        write_file(),
        replace(),
        run_command(),
        grep_search(),
        glob(),
        pty_spawn(),
        pty_write(),
        pty_read(),
        pty_close(),
        pty_list(),
        rebirth(),
        leave_verdict(),
        sleep(),
        reply_to_arbitrator(),
    };
}

std::vector<ToolDef> ToolDef::manager_tools() {
    auto roles = default_role_names();
    return {
        delegate_task(roles),
        create_plan(),
        archive_current_plan(),
        pause_subagent(),
        resume_subagent(),
        read_file(),
        grep_search(),
        glob(),
        rebirth(),
        sleep(),
        reply_to_arbitrator(),
    };
}

Json ChatRequest::to_json() const {
    Json obj = Json::object({{"model", model}});
    Json::Array msgs;
    msgs.reserve(messages.size());
    for (const auto& m : messages) msgs.push_back(m.to_json());
    obj["messages"] = Json(std::move(msgs));
    if (temperature.has_value()) obj["temperature"] = static_cast<double>(*temperature);
    if (top_p.has_value()) obj["top_p"] = static_cast<double>(*top_p);
    if (frequency_penalty.has_value()) obj["frequency_penalty"] = static_cast<double>(*frequency_penalty);
    if (presence_penalty.has_value()) obj["presence_penalty"] = static_cast<double>(*presence_penalty);
    if (stream.has_value()) obj["stream"] = *stream;
    if (enable_thinking.has_value()) obj["enable_thinking"] = *enable_thinking;
    if (reasoning_effort.has_value()) obj["reasoning_effort"] = *reasoning_effort;
    if (tools.has_value()) {
        Json::Array tarr;
        tarr.reserve(tools->size());
        for (const auto& td : *tools) tarr.push_back(td.to_json());
        obj["tools"] = Json(std::move(tarr));
    }
    return obj;
}

std::optional<ChatChunk> ChatChunk::from_json(const Json& j) {
    if (!j.is_object()) return std::nullopt;
    ChatChunk chunk;
    if (const Json* idp = j.get("id"); idp && idp->is_string()) {
        chunk.id = idp->as_string();
    }
    if (const Json* chp = j.get("choices"); chp && chp->is_array()) {
        for (const auto& item : chp->as_array()) {
            if (!item.is_object()) continue;
            ChunkChoice cc;
            if (const Json* fr = item.get("finish_reason"); fr && fr->is_string()) {
                cc.finish_reason = fr->as_string();
            }
            if (const Json* dp = item.get("delta"); dp && dp->is_object()) {
                if (const Json* cp = dp->get("content"); cp && cp->is_string()) {
                    cc.delta.content = cp->as_string();
                }
                if (const Json* rp = dp->get("reasoning_content"); rp && rp->is_string()) {
                    cc.delta.reasoning_content = rp->as_string();
                } else if (const Json* rp2 = dp->get("reasoning"); rp2 && rp2->is_string()) {
                    cc.delta.reasoning_content = rp2->as_string();
                }
                if (const Json* tcp = dp->get("tool_calls"); tcp && tcp->is_array()) {
                    std::vector<ChunkToolCall> tcs;
                    for (const auto& tc_j : tcp->as_array()) {
                        if (!tc_j.is_object()) continue;
                        ChunkToolCall ctc;
                        ctc.index = static_cast<std::size_t>(tc_j.value("index", Json(0)).as_u64(0));
                        if (const Json* tid = tc_j.get("id"); tid && tid->is_string()) {
                            ctc.id = tid->as_string();
                        }
                        if (const Json* fn = tc_j.get("function"); fn && fn->is_object()) {
                            ChunkToolFunction ctf;
                            if (const Json* n = fn->get("name"); n && n->is_string()) {
                                ctf.name = n->as_string();
                            }
                            if (const Json* a = fn->get("arguments"); a && a->is_string()) {
                                ctf.arguments = a->as_string();
                            }
                            ctc.function = std::move(ctf);
                        }
                        tcs.push_back(std::move(ctc));
                    }
                    cc.delta.tool_calls = std::move(tcs);
                }
            }
            chunk.choices.push_back(std::move(cc));
        }
    }
    return chunk;
}

} // namespace marmel::types

// SPDX-License-Identifier: AGPL-3.0-only
// Detailed session I/O, LLM, tool, delegation, validation, plan, MCP, and
// stream-preemption debug logging when `--debug` is active.
// Rust origin: src/debug_log.rs.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "marmel/config.hpp"
#include "marmel/json.hpp"
#include "marmel/types.hpp"

namespace marmel::debug_log {

inline constexpr std::string_view DEFAULT_DEBUG_LOG_NAME = "debug.log";

struct LlmReplySummary {
    std::string reasoning;
    std::string content;
    std::vector<types::ToolCall> tool_calls;
};

void init(std::optional<std::filesystem::path> path = std::nullopt);
bool is_enabled() noexcept;
void set_enabled(bool enabled) noexcept;
std::optional<std::filesystem::path> debug_log_path();
void log_raw(std::string_view text);

void log_llm_request(std::string_view url, std::string_view model, const Json& payload);
void log_llm_response(std::string_view url,
                      std::string_view model,
                      std::uint16_t status,
                      std::uint64_t elapsed_ms,
                      const LlmReplySummary& reply);
void log_llm_progress(std::string_view url,
                      std::string_view model,
                      std::uint64_t elapsed_ms,
                      std::size_t reasoning_len,
                      std::size_t content_len,
                      std::size_t approx_tokens);
void log_llm_error(std::string_view url,
                   std::string_view model,
                   std::uint64_t elapsed_ms,
                   std::string_view err_str);

void log_tool_invocation(std::string_view caller, std::string_view tool_name, const Json& args);
void log_tool_result(std::string_view caller,
                     std::string_view tool_name,
                     std::uint64_t elapsed_ms,
                     std::string_view result,
                     bool is_err);

void log_session_start(const config::Config& cfg, std::string_view mode);
void log_user_input(std::string_view source, std::string_view text);
void log_user_output(std::string_view channel, std::string_view text);

void log_delegation_start(std::string_view agent,
                          std::optional<std::string_view> task_id,
                          std::string_view prompt,
                          std::size_t snippets_count);
void log_delegation_finish(std::string_view agent,
                           std::optional<std::string_view> task_id,
                           std::string_view marker,
                           std::uint64_t elapsed_ms,
                           std::string_view deliverable);

void log_validation_verdict(std::string_view agent, bool approved, std::string_view critique);
void log_plan_update(std::string_view action, std::string_view details);

void log_mcp_request(std::string_view server,
                     std::string_view method,
                     const std::optional<Json>& params);
void log_mcp_response(std::string_view server,
                      std::string_view method,
                      std::uint64_t elapsed_ms,
                      std::string_view result,
                      bool is_err);

void log_custom(std::string_view tag, std::string_view message);
void log_stream_pause(std::string_view model, std::string_view user_input, std::size_t tokens_so_far);
void log_stream_resume(std::string_view model, std::size_t partial_chars);
void log_stream_abort(std::string_view model, std::string_view reason);

} // namespace marmel::debug_log

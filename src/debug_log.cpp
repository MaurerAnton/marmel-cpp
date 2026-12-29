// SPDX-License-Identifier: AGPL-3.0-only
// Detailed session I/O, LLM, tool, delegation, validation, plan, MCP, and
// stream-preemption debug logging when `--debug` is active.
// Rust origin: src/debug_log.rs.

#include "marmel/debug_log.hpp"

#include <atomic>
#include <fstream>
#include <mutex>
#include <sstream>

#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

#include "marmel/async_util.hpp"
#include "marmel/harness/workspace.hpp"

namespace marmel::debug_log {

namespace {

std::atomic<bool> g_enabled{false};
std::mutex g_file_mu;
std::ofstream g_file;
std::optional<std::filesystem::path> g_path;

std::uint64_t current_pid() noexcept {
#ifndef _WIN32
    return static_cast<std::uint64_t>(::getpid());
#else
    return static_cast<std::uint64_t>(::_getpid());
#endif
}

std::string repeat_char(char c, std::size_t n) {
    return std::string(n, c);
}

} // namespace

void init(std::optional<std::filesystem::path> path) {
    std::filesystem::path log_path;
    if (path.has_value()) {
        log_path = std::move(*path);
    } else {
        auto ws = harness::workspace::Workspace::create_default();
        if (ws.has_value()) {
            log_path = ws->root() / std::string(DEFAULT_DEBUG_LOG_NAME);
        } else {
            log_path = std::filesystem::path(std::string(DEFAULT_DEBUG_LOG_NAME));
        }
    }

    if (log_path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(log_path.parent_path(), ec);
    }

    {
        std::lock_guard<std::mutex> lock(g_file_mu);
        if (g_file.is_open()) {
            g_file.close();
        }
        g_file.open(log_path, std::ios::out | std::ios::app);
        if (!g_file.is_open()) {
            return;
        }
        g_path = log_path;
        g_enabled.store(true, std::memory_order_seq_cst);
    }

    std::string sep = repeat_char('=', 80);
    std::ostringstream oss;
    oss << "\n\n" << sep << "\n=== MARMEL DEBUG LOG STARTED [" << async::utc_now_rfc3339()
        << "] (PID: " << current_pid() << ") ===\n" << sep << "\n";
    log_raw(oss.str());
}

bool is_enabled() noexcept {
    return g_enabled.load(std::memory_order_relaxed);
}

void set_enabled(bool enabled) noexcept {
    g_enabled.store(enabled, std::memory_order_seq_cst);
}

std::optional<std::filesystem::path> debug_log_path() {
    std::lock_guard<std::mutex> lock(g_file_mu);
    return g_path;
}

void log_raw(std::string_view text) {
    if (!is_enabled()) return;
    std::lock_guard<std::mutex> lock(g_file_mu);
    if (g_file.is_open()) {
        g_file.write(text.data(), static_cast<std::streamsize>(text.size()));
        g_file.flush();
    }
}

void log_llm_request(std::string_view url, std::string_view model, const Json& payload) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string json_pretty = payload.dump_pretty();
    std::string sep = repeat_char('-', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] >>> [LLM REQUEST] POST " << url << "\n"
        << "Model: " << model << "\nPayload:\n" << json_pretty << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_llm_response(std::string_view url,
                      std::string_view model,
                      std::uint16_t status,
                      std::uint64_t elapsed_ms,
                      const LlmReplySummary& reply) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string tool_calls_str = "None";
    if (!reply.tool_calls.empty()) {
        Json::Array arr;
        arr.reserve(reply.tool_calls.size());
        for (const auto& tc : reply.tool_calls) arr.push_back(tc.to_json());
        tool_calls_str = Json(std::move(arr)).dump_pretty();
    }
    std::string sep = repeat_char('-', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] <<< [LLM RESPONSE] HTTP " << status
        << " (elapsed: " << elapsed_ms << "ms)\nURL: " << url << " | Model: " << model
        << "\nReasoning / Thinking:\n" << (reply.reasoning.empty() ? "(none)" : reply.reasoning)
        << "\nContent:\n" << (reply.content.empty() ? "(none)" : reply.content)
        << "\nTool Calls:\n" << tool_calls_str << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_llm_progress(std::string_view url,
                      std::string_view model,
                      std::uint64_t elapsed_ms,
                      std::size_t reasoning_len,
                      std::size_t content_len,
                      std::size_t approx_tokens) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::ostringstream oss;
    oss << "[" << now << "] ... [LLM STREAM PROGRESS] (elapsed: " << elapsed_ms
        << "ms) URL: " << url << " | Model: " << model << " | ~" << approx_tokens
        << " tokens | reasoning: " << reasoning_len << " chars | content: " << content_len
        << " chars\n";
    log_raw(oss.str());
}

void log_llm_error(std::string_view url,
                   std::string_view model,
                   std::uint64_t elapsed_ms,
                   std::string_view err_str) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('-', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] <<< [LLM ERROR] (elapsed: " << elapsed_ms
        << "ms)\nURL: " << url << " | Model: " << model << "\nError:\n" << err_str
        << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_tool_invocation(std::string_view caller, std::string_view tool_name, const Json& args) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('.', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] >>> [TOOL INVOCATION]\nCaller: " << caller
        << "\nTool: " << tool_name << "\nArguments:\n" << args.dump_pretty()
        << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_tool_result(std::string_view caller,
                     std::string_view tool_name,
                     std::uint64_t elapsed_ms,
                     std::string_view result,
                     bool is_err) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('.', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] <<< [TOOL RESULT: " << (is_err ? "ERROR" : "OK")
        << "] (elapsed: " << elapsed_ms << "ms)\nCaller: " << caller
        << "\nTool: " << tool_name << "\nOutput:\n" << result << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_session_start(const config::Config& cfg, std::string_view mode) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('=', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] === [SESSION START] mode: " << mode
        << " (PID: " << current_pid() << ") ===\nBackend: " << cfg.backend_url
        << "\nModel: " << cfg.model << "\nContext tokens: " << cfg.max_context_tokens
        << "\nSpecialists: [";
    bool first = true;
    for (const auto& [k, _] : cfg.orchestration.specialists) {
        if (!first) oss << ", ";
        oss << "\"" << k << "\"";
        first = false;
    }
    oss << "]\nMCP servers: [";
    first = true;
    for (const auto& [k, _] : cfg.mcp_servers) {
        if (!first) oss << ", ";
        oss << "\"" << k << "\"";
        first = false;
    }
    oss << "]\n" << sep << "\n";
    log_raw(oss.str());
}

void log_user_input(std::string_view source, std::string_view text) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('#', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] >>> [USER INPUT] (source: " << source << ")\n"
        << text << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_user_output(std::string_view channel, std::string_view text) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('#', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] <<< [USER OUTPUT] (channel: " << channel << ")\n"
        << text << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_delegation_start(std::string_view agent,
                          std::optional<std::string_view> task_id,
                          std::string_view prompt,
                          std::size_t snippets_count) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('*', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] >>> [DELEGATION START] Agent: " << agent
        << " | Task ID: " << (task_id.has_value() ? *task_id : "(none)")
        << " | Snippets: " << snippets_count << "\nPrompt:\n" << prompt << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_delegation_finish(std::string_view agent,
                           std::optional<std::string_view> task_id,
                           std::string_view marker,
                           std::uint64_t elapsed_ms,
                           std::string_view deliverable) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('*', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] <<< [DELEGATION FINISH] Agent: " << agent
        << " | Task ID: " << (task_id.has_value() ? *task_id : "(none)")
        << " | Marker: " << marker << " (elapsed: " << elapsed_ms << "ms)\nDeliverable:\n"
        << deliverable << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_validation_verdict(std::string_view agent, bool approved, std::string_view critique) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('^', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] <<< [VALIDATION VERDICT: "
        << (approved ? "APPROVED" : "REJECTED") << "] Target Agent: " << agent
        << "\nCritique:\n" << critique << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_plan_update(std::string_view action, std::string_view details) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('~', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] === [PLAN UPDATE: " << action << "] ===\n"
        << details << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_mcp_request(std::string_view server,
                     std::string_view method,
                     const std::optional<Json>& params) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char(':', 80);
    std::string params_str = params.has_value() ? params->dump_pretty() : "null";
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] >>> [MCP REQUEST] Server: " << server
        << " | Method: " << method << "\nParams:\n" << params_str << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_mcp_response(std::string_view server,
                      std::string_view method,
                      std::uint64_t elapsed_ms,
                      std::string_view result,
                      bool is_err) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char(':', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] <<< [MCP RESPONSE: " << (is_err ? "ERROR" : "OK")
        << "] Server: " << server << " | Method: " << method << " (elapsed: " << elapsed_ms
        << "ms)\nResult:\n" << result << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_custom(std::string_view tag, std::string_view message) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::ostringstream oss;
    oss << "[" << now << "] [" << tag << "] " << message << "\n";
    log_raw(oss.str());
}

void log_stream_pause(std::string_view model, std::string_view user_input, std::size_t tokens_so_far) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('~', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] ||| [STREAM PAUSE] model: " << model
        << " (tokens so far: " << tokens_so_far << ")\nUser instruction: " << user_input
        << "\n" << sep << "\n";
    log_raw(oss.str());
}

void log_stream_resume(std::string_view model, std::size_t partial_chars) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('~', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] ||| [STREAM RESUME] model: " << model
        << " (resuming from " << partial_chars << " chars prefix)\n" << sep << "\n";
    log_raw(oss.str());
}

void log_stream_abort(std::string_view model, std::string_view reason) {
    if (!is_enabled()) return;
    std::string now = async::utc_now_rfc3339();
    std::string sep = repeat_char('~', 80);
    std::ostringstream oss;
    oss << "\n" << sep << "\n[" << now << "] ||| [STREAM ABORT] model: " << model
        << " (reason: " << reason << ")\n" << sep << "\n";
    log_raw(oss.str());
}

} // namespace marmel::debug_log

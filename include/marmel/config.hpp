// SPDX-License-Identifier: AGPL-3.0-only
// Configuration schema, TOML loading, precedence merging, path expansion, and
// runtime configuration accessors for marmel-cpp.
// Rust origin: src/config.rs.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace marmel::harness::workspace {
struct GitWorkspace;
} // namespace marmel::harness::workspace

namespace marmel::harness::pty {
struct OptOut;
} // namespace marmel::harness::pty

namespace marmel::mcp {

inline constexpr std::uint64_t DEFAULT_MCP_REQUEST_TIMEOUT_SECS = 180;
inline constexpr std::uint64_t DEFAULT_MCP_IDLE_TIMEOUT_SECS = 300;

struct McpServerConfig {
    std::optional<std::string> command;
    std::vector<std::string> args;
    std::map<std::string, std::string> env;
    std::optional<std::string> url;
    std::optional<std::string> prompt;
    std::optional<std::uint64_t> idle_timeout_secs;
    std::optional<std::uint64_t> request_timeout_secs;

    std::chrono::seconds request_timeout() const noexcept {
        return std::chrono::seconds(request_timeout_secs.value_or(DEFAULT_MCP_REQUEST_TIMEOUT_SECS));
    }

    std::chrono::seconds idle_timeout() const noexcept {
        return std::chrono::seconds(idle_timeout_secs.value_or(DEFAULT_MCP_IDLE_TIMEOUT_SECS));
    }

    bool operator==(const McpServerConfig& o) const = default;
};

} // namespace marmel::mcp

namespace marmel::config {

inline constexpr std::size_t DEFAULT_MAX_RECURSION_DEPTH = 3;
inline constexpr std::size_t DEFAULT_MAX_THINKING_TOKENS = 32768;
inline constexpr std::uint64_t DEFAULT_COMMAND_TIMEOUT_SECS = 60;
inline constexpr std::uint64_t MIN_COMMAND_TIMEOUT_SECS = 1;
inline constexpr std::uint64_t MAX_COMMAND_TIMEOUT_SECS = 300;
inline constexpr std::uint64_t DEFAULT_MANAGER_TURN_HARD_CAP_SECS = 3 * 60 * 60;
inline constexpr std::uint64_t MIN_MANAGER_TURN_HARD_CAP_SECS = 600;
inline constexpr std::uint64_t MAX_MANAGER_TURN_HARD_CAP_SECS = 7 * 24 * 60 * 60;
inline constexpr std::uint64_t DEFAULT_SESSION_COMMIT_MIN_INTERVAL_MS = 250;
inline constexpr std::size_t DEFAULT_SESSION_WORKER_MIRROR_MAX_MESSAGES = 4000;
inline constexpr std::uint64_t DEFAULT_SESSION_MAX_BUNDLE_BYTES = 32ULL * 1024ULL * 1024ULL;

inline constexpr std::string_view SESSION_RESUME_ENV = "MARMEL_RESUME";
inline constexpr std::string_view SESSION_DISABLE_ENV = "MARMEL_SESSION_DISABLE";
inline constexpr std::string_view SESSION_COMMIT_MIN_MS_ENV = "MARMEL_SESSION_COMMIT_MIN_MS";
inline constexpr std::string_view SANDBOX_DISABLED_KEY = "sandbox_disabled";
inline constexpr std::string_view MAX_SESSIONS_KEY = "orchestration.concurrency.max_sessions";
inline constexpr std::string_view CONCURRENCY_TABLE = "orchestration.concurrency";
inline constexpr std::size_t MIN_MAX_SESSIONS = 1;

enum class GitWorkflowPolicy {
    Auto,
    Off,
    EnforceWorktree,
};

inline constexpr bool injects_git_block(GitWorkflowPolicy p) noexcept {
    return p == GitWorkflowPolicy::Auto || p == GitWorkflowPolicy::EnforceWorktree;
}

inline constexpr bool requires_isolated_worktree(GitWorkflowPolicy p) noexcept {
    return p == GitWorkflowPolicy::EnforceWorktree;
}

std::string_view git_workflow_policy_str(GitWorkflowPolicy p) noexcept;
std::optional<GitWorkflowPolicy> parse_git_workflow_policy(std::string_view value, std::string* err_out = nullptr);

std::string backend_key(std::string_view url);

struct ConcurrencyConfig {
    std::map<std::string, std::size_t> by_backend;
    std::optional<std::size_t> max_sessions;

    bool is_unlimited() const noexcept {
        return !max_sessions.has_value() && by_backend.empty();
    }

    std::map<std::string, std::size_t> normalized_backends() const;
    std::vector<std::string> suspect_backend_keys() const;

    bool operator==(const ConcurrencyConfig& o) const = default;
};

struct MonitoringConfig {
    bool enabled = true;
    std::size_t repetition_threshold = 5;
    std::size_t min_pattern_len = 5;
    std::size_t max_stream_tokens = 32768;
    std::size_t max_thinking_tokens = DEFAULT_MAX_THINKING_TOKENS;

    bool operator==(const MonitoringConfig& o) const = default;
};

struct Config;

struct SpecialistConfig {
    std::string module;
    std::vector<std::string> tools;
    std::optional<std::string> model;
    std::optional<std::string> backend_url;
    std::vector<std::string> backend_urls;
    std::optional<std::string> auth_token;
    std::optional<std::string> validator_model;
    std::optional<std::string> validator_backend_url;
    std::vector<std::string> validator_backend_urls;
    std::optional<std::string> validator_auth_token;
    std::optional<std::string> validator_reasoning_effort;
    std::optional<std::size_t> max_validator_iterations;
    std::optional<std::size_t> max_fix_loop_rounds;
    std::optional<bool> enable_validator;
    std::optional<std::size_t> max_thinking_tokens;
    std::optional<std::string> reasoning_effort;
    std::vector<std::string> mcp_servers;
    std::optional<std::string> prompt;

    std::vector<std::string> effective_backend_urls(const Config& global) const;
    std::vector<std::string> effective_validator_backend_urls(const Config& global) const;

    bool operator==(const SpecialistConfig& o) const = default;
};

struct OrchestrationConfig {
    std::size_t max_recursion_depth = DEFAULT_MAX_RECURSION_DEPTH;
    std::string manager_module;
    std::map<std::string, SpecialistConfig> specialists;
    std::vector<std::string> mcp_servers;
    ConcurrencyConfig concurrency;

    bool operator==(const OrchestrationConfig& o) const = default;
};

struct Config {
    std::string backend_url = "http://localhost:8000/v1";
    std::vector<std::string> backend_urls;
    std::string auth_token;
    std::string model = "qwen-3.8-27b";
    float temperature = 0.7f;
    float top_p = 0.9f;
    float frequency_penalty = 0.0f;
    float presence_penalty = 0.0f;
    std::size_t max_context_tokens = 8192;
    std::filesystem::path system_prompt_path = "prompts/system.md";
    bool preserve_thinking = true;
    std::uint64_t command_timeout_secs = DEFAULT_COMMAND_TIMEOUT_SECS;
    std::uint64_t manager_turn_hard_cap_secs = DEFAULT_MANAGER_TURN_HARD_CAP_SECS;
    bool sandbox_disabled = false;
    std::vector<std::string> sandbox_extra_readonly_paths;
    std::size_t max_repetition_threshold = 5;
    bool enable_xml_rescue = true;
    std::string ui_mode = "tui";
    bool debug = false;
    std::size_t max_thinking_tokens = DEFAULT_MAX_THINKING_TOKENS;
    std::optional<std::string> reasoning_effort;
    std::optional<MonitoringConfig> monitoring = MonitoringConfig{};
    OrchestrationConfig orchestration;
    std::map<std::string, mcp::McpServerConfig> mcp_servers;
    std::optional<std::string> base_prompt;
    GitWorkflowPolicy git_workflow_policy = GitWorkflowPolicy::Auto;
    std::optional<std::size_t> max_fix_loop_rounds;
    bool session_enabled = true;
    bool session_resume = false;
    std::uint64_t session_commit_min_interval_ms = DEFAULT_SESSION_COMMIT_MIN_INTERVAL_MS;
    std::size_t session_worker_mirror_max_messages = DEFAULT_SESSION_WORKER_MIRROR_MAX_MESSAGES;
    bool session_commit_on_tool_result = true;
    std::uint64_t session_max_bundle_bytes = DEFAULT_SESSION_MAX_BUNDLE_BYTES;

    std::vector<std::string> registered_mcp_server_names() const;
    std::vector<std::string> effective_orchestration_mcp_servers() const;
    std::vector<std::string> effective_specialist_mcp_servers(std::string_view role) const;
    std::vector<std::string> effective_backend_urls() const;
    void expand_paths();
};

struct SessionCap {
    std::optional<std::size_t> limit;
    std::optional<std::string> source;
    std::optional<std::string> rejected;

    bool operator==(const SessionCap& o) const = default;
};

void set_active(Config cfg);
std::optional<Config> get_active();
void clear_active();

std::uint64_t active_command_timeout_secs();
std::uint64_t effective_command_timeout_secs(std::optional<std::uint64_t> requested);
std::uint64_t effective_manager_turn_hard_cap_secs(std::uint64_t configured);
std::uint64_t active_manager_turn_hard_cap_secs();

SessionCap resolve_session_cap(const ConcurrencyConfig& concurrency, std::string_view backend_url);
std::optional<std::size_t> resolve_max_sessions(const ConcurrencyConfig& concurrency, std::string_view backend_url);
std::optional<std::size_t> effective_max_sessions(std::string_view backend_url);
std::optional<std::size_t> effective_parallel_capacity(const Config& cfg);

GitWorkflowPolicy active_git_workflow_policy();
std::string git_prompt_block(const harness::workspace::GitWorkspace& git, GitWorkflowPolicy policy);

bool sandbox_disabled();
harness::pty::OptOut merge_sandbox_opt_out(const harness::pty::OptOut& env_opt_out, bool config_disabled);
harness::pty::OptOut sandbox_opt_out(const harness::pty::OptOut& env_opt_out);

std::optional<bool> env_flag(const std::optional<std::string>& value);
Config apply_session_env(Config cfg,
                         std::optional<std::string> resume,
                         std::optional<std::string> disable,
                         std::optional<std::string> min_ms);

/// Parse a TOML string and merge into `base` (throws on TOML or schema error).
Config parse_and_merge_toml(Config base, std::string_view toml_text);

/// Load configuration according to canonical lookup order + environment overrides.
Config load(std::optional<std::string_view> explicit_path = std::nullopt);

/// Resolve user home directory (HOME -> USERPROFILE -> POSIX getpwuid).
std::optional<std::filesystem::path> home_dir_from_env(std::optional<std::string> home,
                                                       std::optional<std::string> userprofile);
std::optional<std::filesystem::path> home_dir();

} // namespace marmel::config

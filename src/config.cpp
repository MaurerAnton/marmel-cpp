// SPDX-License-Identifier: AGPL-3.0-only
// Configuration schema, TOML loading, precedence merging, path expansion, and
// runtime configuration accessors for marmel-cpp.
// Rust origin: src/config.rs.

#include "marmel/config.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>

#ifndef _WIN32
#include <pwd.h>
#include <unistd.h>
#endif

#include "marmel/async_util.hpp"
#include "marmel/harness/pty.hpp"
#include "marmel/harness/workspace.hpp"
#include "marmel/json.hpp"
#include "marmel/text_util.hpp"
#include "marmel/toml.hpp"

namespace marmel::config {

namespace {

std::shared_mutex g_active_config_mu;
std::optional<Config> g_active_config;

constexpr std::string_view GIT_WORKTREE_PREFER_ANCHOR =
    "Prefer an isolated `git worktree` for this session's work";
constexpr std::string_view GIT_WORKTREE_REQUIRE_REPLACEMENT =
    "Isolated `git worktree` use is REQUIRED for this session's work";
constexpr std::string_view GIT_WORKTREE_REQUIRE_LINE =
    "\n- Isolated `git worktree` use is **REQUIRED** for this session — create it only under the gitignored in-root `.worktrees/<branch>` and always address it as `git -C <path>`.\n";

std::string quote_debug(std::string_view s) {
    return Json(s).dump();
}

std::optional<std::string> get_env_opt(const char* name) {
    const char* v = std::getenv(name);
    if (!v) return std::nullopt;
    return std::string(v);
}

std::vector<std::string> parse_string_array(const Json& node, std::string_view field_name) {
    if (!node.is_array()) {
        throw toml::TomlParseError("config field '" + std::string(field_name) + "' must be an array of strings");
    }
    std::vector<std::string> out;
    for (const auto& el : node.as_array()) {
        if (!el.is_string()) {
            throw toml::TomlParseError("config field '" + std::string(field_name) + "' elements must be strings");
        }
        out.push_back(el.as_string());
    }
    return out;
}

std::uint64_t parse_u64_field(const Json& node, std::string_view field_name) {
    auto v = node.as_u64_opt();
    if (!v.has_value()) {
        throw toml::TomlParseError("config field '" + std::string(field_name) + "' must be a non-negative integer");
    }
    return *v;
}

std::size_t parse_usize_field(const Json& node, std::string_view field_name) {
    return static_cast<std::size_t>(parse_u64_field(node, field_name));
}

float parse_f32_field(const Json& node, std::string_view field_name) {
    auto v = node.as_f64_opt();
    if (!v.has_value()) {
        throw toml::TomlParseError("config field '" + std::string(field_name) + "' must be a number");
    }
    return static_cast<float>(*v);
}

bool parse_bool_field(const Json& node, std::string_view field_name) {
    auto v = node.as_bool_opt();
    if (!v.has_value()) {
        throw toml::TomlParseError("config field '" + std::string(field_name) + "' must be a boolean");
    }
    return *v;
}

std::string parse_str_field(const Json& node, std::string_view field_name) {
    if (!node.is_string()) {
        throw toml::TomlParseError("config field '" + std::string(field_name) + "' must be a string");
    }
    return node.as_string();
}

const Json* first_key(const Json& obj, std::initializer_list<const char*> keys) {
    for (const char* k : keys) {
        if (const Json* p = obj.get(k)) return p;
    }
    return nullptr;
}

mcp::McpServerConfig parse_mcp_server_config(const Json& obj, std::string_view name) {
    if (!obj.is_object()) {
        throw toml::TomlParseError("mcp_servers." + std::string(name) + " must be a table");
    }
    mcp::McpServerConfig sc;
    if (const Json* v = obj.get("command")) sc.command = parse_str_field(*v, "command");
    if (const Json* v = obj.get("args")) sc.args = parse_string_array(*v, "args");
    if (const Json* v = obj.get("env")) {
        if (!v->is_object()) {
            throw toml::TomlParseError("mcp_servers." + std::string(name) + ".env must be a table");
        }
        for (const auto& [ek, ev] : v->as_object()) {
            sc.env[ek] = parse_str_field(ev, "env." + ek);
        }
    }
    if (const Json* v = obj.get("url")) sc.url = parse_str_field(*v, "url");
    if (const Json* v = first_key(obj, {"prompt", "instructions", "system_prompt"})) {
        sc.prompt = parse_str_field(*v, "prompt");
    }
    if (const Json* v = obj.get("idle_timeout_secs")) {
        sc.idle_timeout_secs = parse_u64_field(*v, "idle_timeout_secs");
    }
    if (const Json* v = first_key(obj, {"request_timeout_secs", "timeout_secs", "timeout"})) {
        sc.request_timeout_secs = parse_u64_field(*v, "request_timeout_secs");
    }
    return sc;
}

SpecialistConfig parse_specialist_config(const Json& obj, std::string_view role) {
    if (!obj.is_object()) {
        throw toml::TomlParseError("orchestration.specialists." + std::string(role) + " must be a table");
    }
    SpecialistConfig sc;
    if (const Json* v = obj.get("module")) sc.module = parse_str_field(*v, "module");
    if (const Json* v = obj.get("tools")) sc.tools = parse_string_array(*v, "tools");
    if (const Json* v = obj.get("model")) sc.model = parse_str_field(*v, "model");
    if (const Json* v = obj.get("backend_url")) sc.backend_url = parse_str_field(*v, "backend_url");
    if (const Json* v = obj.get("backend_urls")) sc.backend_urls = parse_string_array(*v, "backend_urls");
    if (const Json* v = obj.get("auth_token")) sc.auth_token = parse_str_field(*v, "auth_token");
    if (const Json* v = obj.get("validator_model")) sc.validator_model = parse_str_field(*v, "validator_model");
    if (const Json* v = obj.get("validator_backend_url")) {
        sc.validator_backend_url = parse_str_field(*v, "validator_backend_url");
    }
    if (const Json* v = obj.get("validator_backend_urls")) {
        sc.validator_backend_urls = parse_string_array(*v, "validator_backend_urls");
    }
    if (const Json* v = obj.get("validator_auth_token")) {
        sc.validator_auth_token = parse_str_field(*v, "validator_auth_token");
    }
    if (const Json* v = obj.get("validator_reasoning_effort")) {
        sc.validator_reasoning_effort = parse_str_field(*v, "validator_reasoning_effort");
    }
    if (const Json* v = obj.get("max_validator_iterations")) {
        sc.max_validator_iterations = parse_usize_field(*v, "max_validator_iterations");
    }
    if (const Json* v = obj.get("max_fix_loop_rounds")) {
        sc.max_fix_loop_rounds = parse_usize_field(*v, "max_fix_loop_rounds");
    }
    if (const Json* v = first_key(obj, {"enable_validator", "auto_validate", "enable_validation"})) {
        sc.enable_validator = parse_bool_field(*v, "enable_validator");
    }
    if (const Json* v = first_key(obj, {"max_thinking_tokens", "reasoning_budget", "thinking_budget"})) {
        sc.max_thinking_tokens = parse_usize_field(*v, "max_thinking_tokens");
    }
    if (const Json* v = obj.get("reasoning_effort")) {
        sc.reasoning_effort = parse_str_field(*v, "reasoning_effort");
    }
    if (const Json* v = obj.get("mcp_servers")) {
        sc.mcp_servers = parse_string_array(*v, "mcp_servers");
    }
    if (const Json* v = first_key(obj, {"prompt", "instructions", "system_prompt", "base_prompt"})) {
        sc.prompt = parse_str_field(*v, "prompt");
    }
    return sc;
}

void warn_suspect_backend_keys(const ConcurrencyConfig& concurrency) {
    for (const auto& key : concurrency.suspect_backend_keys()) {
        async::log_warn(
            "config",
            std::string(CONCURRENCY_TABLE) + "." + quote_debug(key) +
                " is not a backend URL: a typo in this table becomes an override key that can never match a backend, so it does nothing");
    }
}

std::optional<std::filesystem::path> resolve_config_path(std::optional<std::string_view> explicit_path) {
    if (explicit_path.has_value()) {
        return std::filesystem::path(*explicit_path);
    }
    std::error_code ec;
    auto cwd = std::filesystem::current_path(ec);
    if (!ec) {
        constexpr std::array<std::string_view, 4> local_names = {
            "marmel.toml",
            ".marmel.toml",
            ".marmel/marmel.toml",
            ".marmel/config.toml",
        };
        for (auto name : local_names) {
            auto candidate = cwd / std::string(name);
            if (std::filesystem::exists(candidate, ec)) {
                return candidate;
            }
        }
    }
    if (auto home = home_dir()) {
        constexpr std::array<std::string_view, 4> home_paths = {
            ".marmel/marmel.toml",
            ".marmel/config.toml",
            ".config/marmel/config.toml",
            ".config/marmel/marmel.toml",
        };
        for (auto rel : home_paths) {
            auto candidate = *home / std::string(rel);
            if (std::filesystem::exists(candidate, ec)) {
                return candidate;
            }
        }
    }
    return std::nullopt;
}

} // namespace

std::string_view git_workflow_policy_str(GitWorkflowPolicy p) noexcept {
    switch (p) {
        case GitWorkflowPolicy::Auto: return "auto";
        case GitWorkflowPolicy::Off: return "off";
        case GitWorkflowPolicy::EnforceWorktree: return "enforce_worktree";
    }
    return "auto";
}

std::optional<GitWorkflowPolicy> parse_git_workflow_policy(std::string_view value, std::string* err_out) {
    if (value == "auto") return GitWorkflowPolicy::Auto;
    if (value == "off") return GitWorkflowPolicy::Off;
    if (value == "enforce_worktree") return GitWorkflowPolicy::EnforceWorktree;
    if (err_out) {
        *err_out = "invalid git_workflow_policy " + quote_debug(value) +
                   ": expected \"auto\", \"off\" or \"enforce_worktree\"";
    }
    return std::nullopt;
}

std::string backend_key(std::string_view url) {
    auto trimmed = text_util::trim(url);
    while (!trimmed.empty() && trimmed.back() == '/') {
        trimmed.remove_suffix(1);
    }
    return std::string(trimmed);
}

std::map<std::string, std::size_t> ConcurrencyConfig::normalized_backends() const {
    std::map<std::string, std::size_t> normalized;
    // by_backend is std::map (already sorted lexicographically), first entry wins.
    for (const auto& [k, v] : by_backend) {
        normalized.emplace(backend_key(k), v);
    }
    return normalized;
}

std::vector<std::string> ConcurrencyConfig::suspect_backend_keys() const {
    std::vector<std::string> suspects;
    for (const auto& [k, _] : by_backend) {
        auto trimmed = text_util::trim(k);
        if (!trimmed.starts_with("http://") && !trimmed.starts_with("https://")) {
            suspects.push_back(k);
        }
    }
    std::sort(suspects.begin(), suspects.end());
    return suspects;
}

std::vector<std::string> SpecialistConfig::effective_backend_urls(const Config& global) const {
    if (!backend_urls.empty()) {
        return backend_urls;
    }
    if (backend_url.has_value()) {
        return {*backend_url};
    }
    return global.effective_backend_urls();
}

std::vector<std::string> SpecialistConfig::effective_validator_backend_urls(const Config& global) const {
    if (!validator_backend_urls.empty()) {
        return validator_backend_urls;
    }
    if (validator_backend_url.has_value()) {
        return {*validator_backend_url};
    }
    return effective_backend_urls(global);
}

std::vector<std::string> Config::registered_mcp_server_names() const {
    std::vector<std::string> names;
    for (const auto& [name, sc] : mcp_servers) {
        bool has_cmd = sc.command.has_value() && !text_util::trim(*sc.command).empty();
        bool has_url = sc.url.has_value() && !text_util::trim(*sc.url).empty();
        bool has_prompt = sc.prompt.has_value() && !text_util::trim(*sc.prompt).empty();
        if (has_cmd || has_url || has_prompt) {
            names.push_back(name);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::vector<std::string> Config::effective_orchestration_mcp_servers() const {
    if (!orchestration.mcp_servers.empty()) {
        return orchestration.mcp_servers;
    }
    return registered_mcp_server_names();
}

std::vector<std::string> Config::effective_specialist_mcp_servers(std::string_view role) const {
    auto it = orchestration.specialists.find(std::string(role));
    if (it != orchestration.specialists.end() && !it->second.mcp_servers.empty()) {
        return it->second.mcp_servers;
    }
    return effective_orchestration_mcp_servers();
}

std::vector<std::string> Config::effective_backend_urls() const {
    if (!backend_urls.empty()) {
        return backend_urls;
    }
    if (!backend_url.empty()) {
        return {backend_url};
    }
    return {};
}

void Config::expand_paths() {
    auto home = home_dir();
    if (!home.has_value()) return;
    std::string raw = system_prompt_path.string();
    if (raw == "~") {
        system_prompt_path = *home;
    } else if (raw.size() >= 2 && raw[0] == '~' && (raw[1] == '/' || raw[1] == '\\')) {
        system_prompt_path = *home / raw.substr(2);
    } else if (system_prompt_path.is_relative()) {
        std::error_code ec;
        auto cwd = std::filesystem::current_path(ec);
        if (ec) cwd = ".";
        system_prompt_path = cwd / system_prompt_path;
    }
}

void set_active(Config cfg) {
    std::unique_lock<std::shared_mutex> lock(g_active_config_mu);
    g_active_config = std::move(cfg);
}

std::optional<Config> get_active() {
    std::shared_lock<std::shared_mutex> lock(g_active_config_mu);
    return g_active_config;
}

void clear_active() {
    std::unique_lock<std::shared_mutex> lock(g_active_config_mu);
    g_active_config.reset();
}

std::uint64_t active_command_timeout_secs() {
    auto cfg = get_active();
    if (!cfg.has_value()) return DEFAULT_COMMAND_TIMEOUT_SECS;
    std::uint64_t configured = cfg->command_timeout_secs;
    std::uint64_t applied = std::clamp(configured, MIN_COMMAND_TIMEOUT_SECS, MAX_COMMAND_TIMEOUT_SECS);
    if (applied != configured) {
        async::log_warn(
            "config",
            "configured command_timeout_secs is out of range; clamped (" +
                std::to_string(configured) + "s -> " + std::to_string(applied) + "s)");
    }
    return applied;
}

std::uint64_t effective_command_timeout_secs(std::optional<std::uint64_t> requested) {
    if (requested.has_value()) {
        std::uint64_t applied = std::clamp(*requested, MIN_COMMAND_TIMEOUT_SECS, MAX_COMMAND_TIMEOUT_SECS);
        if (applied != *requested) {
            async::log_debug(
                "config",
                "per-call timeout override is out of range; clamped (" +
                    std::to_string(*requested) + "s -> " + std::to_string(applied) + "s)");
        }
        return applied;
    }
    return active_command_timeout_secs();
}

std::uint64_t effective_manager_turn_hard_cap_secs(std::uint64_t configured) {
    std::uint64_t applied =
        std::clamp(configured, MIN_MANAGER_TURN_HARD_CAP_SECS, MAX_MANAGER_TURN_HARD_CAP_SECS);
    if (applied != configured) {
        async::log_warn(
            "config",
            "configured manager_turn_hard_cap_secs is out of range; clamped (" +
                std::to_string(configured) + "s -> " + std::to_string(applied) + "s)");
    }
    return applied;
}

std::uint64_t active_manager_turn_hard_cap_secs() {
    auto cfg = get_active();
    if (!cfg.has_value()) return DEFAULT_MANAGER_TURN_HARD_CAP_SECS;
    return effective_manager_turn_hard_cap_secs(cfg->manager_turn_hard_cap_secs);
}

SessionCap resolve_session_cap(const ConcurrencyConfig& concurrency, std::string_view backend_url) {
    std::string key = backend_key(backend_url);
    auto normalized = concurrency.normalized_backends();
    std::optional<std::size_t> raw;
    std::optional<std::string> source;

    if (auto it = normalized.find(key); it != normalized.end()) {
        raw = it->second;
        source = std::string(CONCURRENCY_TABLE) + "." + quote_debug(key);
    } else if (concurrency.max_sessions.has_value()) {
        raw = *concurrency.max_sessions;
        source = std::string(MAX_SESSIONS_KEY);
    }

    if (raw.has_value() && *raw < MIN_MAX_SESSIONS) {
        std::string src = source.value_or(std::string(MAX_SESSIONS_KEY));
        return SessionCap{
            std::nullopt,
            source,
            src + " = " + std::to_string(*raw) + " is below the minimum usable cap of " +
                std::to_string(MIN_MAX_SESSIONS),
        };
    }
    return SessionCap{raw, source, std::nullopt};
}

std::optional<std::size_t> resolve_max_sessions(const ConcurrencyConfig& concurrency,
                                                std::string_view backend_url) {
    auto cap = resolve_session_cap(concurrency, backend_url);
    if (cap.rejected.has_value()) {
        async::log_warn(
            "config",
            "configured concurrency cap is unusable; failing open to unlimited: " + *cap.rejected);
    }
    return cap.limit;
}

std::optional<std::size_t> effective_max_sessions(std::string_view backend_url) {
    auto cfg = get_active();
    if (!cfg.has_value()) return std::nullopt;
    return resolve_max_sessions(cfg->orchestration.concurrency, backend_url);
}

std::optional<std::size_t> effective_parallel_capacity(const Config& cfg) {
    auto urls = cfg.effective_backend_urls();
    if (urls.empty()) return std::nullopt;
    std::size_t total = 0;
    for (const auto& url : urls) {
        auto cap = resolve_max_sessions(cfg.orchestration.concurrency, url);
        if (!cap.has_value() || *cap < MIN_MAX_SESSIONS) {
            return std::nullopt;
        }
        total += *cap;
    }
    return total > 0 ? std::optional<std::size_t>(total) : std::nullopt;
}

GitWorkflowPolicy active_git_workflow_policy() {
    auto cfg = get_active();
    return cfg.has_value() ? cfg->git_workflow_policy : GitWorkflowPolicy::Auto;
}

std::string git_prompt_block(const harness::workspace::GitWorkspace& git, GitWorkflowPolicy policy) {
    if (!injects_git_block(policy)) {
        return {};
    }
    std::string block = harness::workspace::format_git_prompt_block(git);
    if (block.empty() || !requires_isolated_worktree(policy)) {
        return block;
    }
    auto pos = block.find(GIT_WORKTREE_PREFER_ANCHOR);
    if (pos != std::string::npos) {
        block.replace(pos, GIT_WORKTREE_PREFER_ANCHOR.size(), GIT_WORKTREE_REQUIRE_REPLACEMENT);
        return block;
    }
    block.append(GIT_WORKTREE_REQUIRE_LINE);
    return block;
}

bool sandbox_disabled() {
    auto cfg = get_active();
    return cfg.has_value() && cfg->sandbox_disabled;
}

harness::pty::OptOut merge_sandbox_opt_out(const harness::pty::OptOut& env_opt_out,
                                           bool config_disabled) {
    if (env_opt_out.is_explicit) {
        return env_opt_out;
    }
    if (config_disabled) {
        return harness::pty::OptOut::make_explicit(std::string(SANDBOX_DISABLED_KEY) + "=true");
    }
    return harness::pty::OptOut::none();
}

harness::pty::OptOut sandbox_opt_out(const harness::pty::OptOut& env_opt_out) {
    return merge_sandbox_opt_out(env_opt_out, sandbox_disabled());
}

std::optional<bool> env_flag(const std::optional<std::string>& value) {
    if (!value.has_value()) return std::nullopt;
    std::string low = text_util::to_ascii_lower(text_util::trim(*value));
    if (low == "1" || low == "true" || low == "yes" || low == "on") return true;
    if (low == "0" || low == "false" || low == "no" || low == "off") return false;
    return std::nullopt;
}

Config apply_session_env(Config cfg,
                         std::optional<std::string> resume,
                         std::optional<std::string> disable,
                         std::optional<std::string> min_ms) {
    if (auto f = env_flag(resume); f.has_value()) {
        cfg.session_resume = *f;
    } else if (resume.has_value()) {
        async::log_warn(
            "config",
            std::string(SESSION_RESUME_ENV) + "=" + quote_debug(*resume) +
                " is not a recognized boolean; keeping session_resume=" +
                (cfg.session_resume ? "true" : "false"));
    }

    auto dis = env_flag(disable);
    if (dis.has_value() && *dis) {
        cfg.session_enabled = false;
    } else if (disable.has_value() && !dis.has_value()) {
        async::log_warn(
            "config",
            std::string(SESSION_DISABLE_ENV) + "=" + quote_debug(*disable) +
                " is not a recognized boolean; capture stays enabled=" +
                (cfg.session_enabled ? "true" : "false"));
    }

    if (min_ms.has_value()) {
        std::string trimmed(text_util::trim(*min_ms));
        bool valid = !trimmed.empty();
        for (char c : trimmed) {
            if (c < '0' || c > '9') {
                valid = false;
                break;
            }
        }
        if (valid) {
            try {
                std::size_t consumed = 0;
                std::uint64_t val = std::stoull(trimmed, &consumed);
                if (consumed == trimmed.size()) {
                    cfg.session_commit_min_interval_ms = val;
                } else {
                    valid = false;
                }
            } catch (...) {
                valid = false;
            }
        }
        if (!valid) {
            async::log_warn(
                "config",
                std::string(SESSION_COMMIT_MIN_MS_ENV) + "=" + quote_debug(*min_ms) +
                    " is not an integer number of milliseconds; keeping session_commit_min_interval_ms=" +
                    std::to_string(cfg.session_commit_min_interval_ms));
        }
    }
    return cfg;
}

Config parse_and_merge_toml(Config base, std::string_view toml_text) {
    Json root = toml::parse(toml_text);
    if (!root.is_object()) {
        throw toml::TomlParseError("top-level TOML document must be a table");
    }

    bool had_backend_url = false;
    if (const Json* v = root.get("backend_urls")) {
        auto urls = parse_string_array(*v, "backend_urls");
        if (!urls.empty()) {
            base.backend_urls = std::move(urls);
            if (!root.contains("backend_url") && !base.backend_urls.empty()) {
                base.backend_url = base.backend_urls.front();
            }
        }
    }
    if (const Json* v = root.get("backend_url")) {
        std::string u = parse_str_field(*v, "backend_url");
        if (!u.empty()) {
            had_backend_url = true;
            base.backend_url = u;
            if (base.backend_urls.empty()) {
                base.backend_urls = {u};
            }
        }
    }
    (void)had_backend_url;

    if (const Json* v = root.get("auth_token")) {
        std::string s = parse_str_field(*v, "auth_token");
        if (!s.empty()) base.auth_token = std::move(s);
    }
    if (const Json* v = root.get("model")) {
        std::string s = parse_str_field(*v, "model");
        if (!s.empty()) base.model = std::move(s);
    }
    if (const Json* v = root.get("ui_mode")) {
        std::string s = parse_str_field(*v, "ui_mode");
        if (!s.empty()) base.ui_mode = std::move(s);
    }
    if (const Json* v = root.get("system_prompt_path")) {
        std::string s = parse_str_field(*v, "system_prompt_path");
        if (!s.empty()) base.system_prompt_path = std::filesystem::path(std::move(s));
    }
    if (const Json* v = root.get("temperature")) base.temperature = parse_f32_field(*v, "temperature");
    if (const Json* v = root.get("top_p")) base.top_p = parse_f32_field(*v, "top_p");
    if (const Json* v = root.get("frequency_penalty")) {
        base.frequency_penalty = parse_f32_field(*v, "frequency_penalty");
    }
    if (const Json* v = root.get("presence_penalty")) {
        base.presence_penalty = parse_f32_field(*v, "presence_penalty");
    }
    if (const Json* v = root.get("max_context_tokens")) {
        base.max_context_tokens = parse_usize_field(*v, "max_context_tokens");
    }
    if (const Json* v = root.get("preserve_thinking")) {
        base.preserve_thinking = parse_bool_field(*v, "preserve_thinking");
    }
    if (const Json* v = root.get("command_timeout_secs")) {
        base.command_timeout_secs = parse_u64_field(*v, "command_timeout_secs");
    }
    if (const Json* v = root.get("manager_turn_hard_cap_secs")) {
        base.manager_turn_hard_cap_secs = parse_u64_field(*v, "manager_turn_hard_cap_secs");
    }
    if (const Json* v = root.get("sandbox_disabled")) {
        base.sandbox_disabled = parse_bool_field(*v, "sandbox_disabled");
    }
    if (const Json* v = root.get("sandbox_extra_readonly_paths")) {
        auto extra = parse_string_array(*v, "sandbox_extra_readonly_paths");
        if (!extra.empty()) {
            base.sandbox_extra_readonly_paths = std::move(extra);
        }
    }
    if (const Json* v = root.get("max_repetition_threshold")) {
        base.max_repetition_threshold = parse_usize_field(*v, "max_repetition_threshold");
    }
    if (const Json* v = root.get("enable_xml_rescue")) {
        base.enable_xml_rescue = parse_bool_field(*v, "enable_xml_rescue");
    }
    if (const Json* v = root.get("max_thinking_tokens")) {
        base.max_thinking_tokens = parse_usize_field(*v, "max_thinking_tokens");
    }
    if (const Json* v = root.get("reasoning_effort")) {
        base.reasoning_effort = parse_str_field(*v, "reasoning_effort");
    }
    if (const Json* v = root.get("base_prompt")) {
        base.base_prompt = parse_str_field(*v, "base_prompt");
    }
    if (const Json* v = root.get("git_workflow_policy")) {
        std::string s = parse_str_field(*v, "git_workflow_policy");
        std::string err;
        auto parsed = parse_git_workflow_policy(s, &err);
        if (!parsed.has_value()) {
            throw toml::TomlParseError(err);
        }
        base.git_workflow_policy = *parsed;
    }
    if (const Json* v = root.get("max_fix_loop_rounds")) {
        base.max_fix_loop_rounds = parse_usize_field(*v, "max_fix_loop_rounds");
    }
    if (const Json* v = root.get("debug")) {
        base.debug = parse_bool_field(*v, "debug");
    }
    if (const Json* v = root.get("session_enabled")) {
        base.session_enabled = parse_bool_field(*v, "session_enabled");
    }
    if (const Json* v = root.get("session_resume")) {
        base.session_resume = parse_bool_field(*v, "session_resume");
    }
    if (const Json* v = root.get("session_commit_min_interval_ms")) {
        base.session_commit_min_interval_ms = parse_u64_field(*v, "session_commit_min_interval_ms");
    }
    if (const Json* v = root.get("session_worker_mirror_max_messages")) {
        base.session_worker_mirror_max_messages =
            parse_usize_field(*v, "session_worker_mirror_max_messages");
    }
    if (const Json* v = root.get("session_commit_on_tool_result")) {
        base.session_commit_on_tool_result = parse_bool_field(*v, "session_commit_on_tool_result");
    }
    if (const Json* v = root.get("session_max_bundle_bytes")) {
        base.session_max_bundle_bytes = parse_u64_field(*v, "session_max_bundle_bytes");
    }

    if (const Json* mon = root.get("monitoring")) {
        if (!mon->is_object()) {
            throw toml::TomlParseError("[monitoring] must be a table");
        }
        if (!base.monitoring.has_value()) base.monitoring = MonitoringConfig{};
        if (const Json* v = mon->get("enabled")) base.monitoring->enabled = parse_bool_field(*v, "monitoring.enabled");
        if (const Json* v = mon->get("repetition_threshold")) {
            base.monitoring->repetition_threshold = parse_usize_field(*v, "monitoring.repetition_threshold");
        }
        if (const Json* v = mon->get("min_pattern_len")) {
            base.monitoring->min_pattern_len = parse_usize_field(*v, "monitoring.min_pattern_len");
        }
        if (const Json* v = mon->get("max_stream_tokens")) {
            base.monitoring->max_stream_tokens = parse_usize_field(*v, "monitoring.max_stream_tokens");
        }
        if (const Json* v = mon->get("max_thinking_tokens")) {
            base.monitoring->max_thinking_tokens = parse_usize_field(*v, "monitoring.max_thinking_tokens");
        }
    }

    if (const Json* orch = root.get("orchestration")) {
        if (!orch->is_object()) {
            throw toml::TomlParseError("[orchestration] must be a table");
        }
        if (const Json* v = orch->get("max_recursion_depth")) {
            base.orchestration.max_recursion_depth =
                parse_usize_field(*v, "orchestration.max_recursion_depth");
        }
        if (const Json* v = orch->get("manager_module")) {
            std::string m = parse_str_field(*v, "orchestration.manager_module");
            if (!m.empty()) base.orchestration.manager_module = std::move(m);
        }
        if (const Json* v = orch->get("mcp_servers")) {
            auto list = parse_string_array(*v, "orchestration.mcp_servers");
            if (!list.empty()) base.orchestration.mcp_servers = std::move(list);
        }
        if (const Json* specs = orch->get("specialists")) {
            if (!specs->is_object()) {
                throw toml::TomlParseError("[orchestration.specialists] must be a table");
            }
            for (const auto& [role, spec_val] : specs->as_object()) {
                base.orchestration.specialists[role] = parse_specialist_config(spec_val, role);
            }
        }
        if (const Json* conc = orch->get("concurrency")) {
            if (!conc->is_object()) {
                throw toml::TomlParseError("[orchestration.concurrency] must be a table");
            }
            for (const auto& [ck, cv] : conc->as_object()) {
                if (ck == "max_sessions") {
                    base.orchestration.concurrency.max_sessions =
                        parse_usize_field(cv, "orchestration.concurrency.max_sessions");
                } else {
                    base.orchestration.concurrency.by_backend[ck] =
                        parse_usize_field(cv, "orchestration.concurrency." + ck);
                }
            }
        }
    }

    if (const Json* mcps = root.get("mcp_servers")) {
        if (!mcps->is_object()) {
            throw toml::TomlParseError("[mcp_servers] must be a table");
        }
        for (const auto& [name, val] : mcps->as_object()) {
            base.mcp_servers[name] = parse_mcp_server_config(val, name);
        }
    }

    return base;
}

Config load(std::optional<std::string_view> explicit_path) {
    Config cfg;
    if (auto path = resolve_config_path(explicit_path)) {
        std::ifstream ifs(*path, std::ios::in | std::ios::binary);
        if (!ifs.is_open()) {
            throw std::runtime_error("reading " + path->string() + ": failed to open file");
        }
        std::ostringstream oss;
        oss << ifs.rdbuf();
        cfg = parse_and_merge_toml(std::move(cfg), oss.str());
        warn_suspect_backend_keys(cfg.orchestration.concurrency);
    }

    if (cfg.auth_token.empty()) {
        if (auto tok = get_env_opt("MARMEL_AUTH_TOKEN"); tok.has_value()) {
            cfg.auth_token = std::move(*tok);
        }
    }
    if (auto url = get_env_opt("MARMEL_BACKEND_URL"); url.has_value() && !text_util::trim(*url).empty()) {
        cfg.backend_url = std::move(*url);
    }
    if (auto m = get_env_opt("MARMEL_MODEL"); m.has_value() && !text_util::trim(*m).empty()) {
        cfg.model = std::move(*m);
    }

    cfg = apply_session_env(
        std::move(cfg),
        get_env_opt(std::string(SESSION_RESUME_ENV).c_str()),
        get_env_opt(std::string(SESSION_DISABLE_ENV).c_str()),
        get_env_opt(std::string(SESSION_COMMIT_MIN_MS_ENV).c_str()));

    cfg.expand_paths();
    return cfg;
}

std::optional<std::filesystem::path> home_dir_from_env(std::optional<std::string> home,
                                                       std::optional<std::string> userprofile) {
    if (home.has_value() && !home->empty()) {
        return std::filesystem::path(std::move(*home));
    }
    if (userprofile.has_value() && !userprofile->empty()) {
        return std::filesystem::path(std::move(*userprofile));
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> home_dir() {
    if (auto d = home_dir_from_env(get_env_opt("HOME"), get_env_opt("USERPROFILE")); d.has_value()) {
        return d;
    }
#ifndef _WIN32
    struct passwd* pw = ::getpwuid(::getuid());
    if (pw && pw->pw_dir && *pw->pw_dir != '\0') {
        return std::filesystem::path(pw->pw_dir);
    }
#endif
    return std::nullopt;
}

} // namespace marmel::config

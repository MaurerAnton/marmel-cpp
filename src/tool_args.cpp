// SPDX-License-Identifier: AGPL-3.0-only
// Single owner of one-line human tool-argument previews and sleep-duration
// extraction/clamping shared across harness, orchestrator, and UI.
// Rust origin: src/tool_args.rs.

#include "marmel/tool_args.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <initializer_list>

#include "marmel/agents/validation.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"

namespace marmel::tool_args {

namespace {

inline constexpr std::string_view ELLIPSIS = "\u2026"; // …
inline constexpr std::size_t CLIP_SLACK = 3;
inline constexpr std::size_t COMMAND_PREVIEW_BUDGET = 40;
inline constexpr std::size_t GENERIC_PREVIEW_BUDGET = 30;
inline constexpr std::size_t DECORATED_BUDGET = 60;

std::string_view first_str(const Json& args, std::initializer_list<const char*> keys) {
    for (const char* k : keys) {
        if (const Json* v = args.get(k); v && v->is_string()) {
            return v->as_string();
        }
    }
    return {};
}

std::size_t byte_len(const Json* value) noexcept {
    if (value && value->is_string()) {
        return value->as_string().size();
    }
    return 0;
}

std::string clip(std::string_view s, std::size_t budget) {
    if (text_util::utf8_char_count(s) <= budget) {
        return std::string(s);
    }
    std::size_t keep = (budget > CLIP_SLACK) ? (budget - CLIP_SLACK) : 0;
    std::string out(text_util::truncate_chars(s, keep));
    out.append(ELLIPSIS);
    return out;
}

std::string_view glob_pattern(const Json& args) {
    return first_str(args, {"pattern"});
}

std::string_view path_arg(const Json& args) {
    return first_str(args, {"path"});
}

std::string_view command_arg(const Json& args) {
    return first_str(args, {"command"});
}

std::string_view delegate_agent(const Json& args) {
    if (const Json* v = args.get("agent_name"); v && v->is_string()) {
        return v->as_string();
    }
    return "specialist";
}

std::optional<std::uint64_t> parse_secs_value(const Json& value) {
    if (auto u = value.as_u64_opt()) {
        return *u;
    }
    if (auto i = value.as_i64_opt()) {
        return (*i > 0) ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(*i))
                        : std::nullopt;
    }
    if (auto d = value.as_f64_opt()) {
        if (std::isfinite(*d) &&
            *d >= static_cast<double>(SLEEP_MIN_SECS) &&
            *d <= static_cast<double>(SLEEP_MAX_SECS)) {
            return static_cast<std::uint64_t>(*d);
        }
        return std::nullopt;
    }
    if (auto s = value.as_str_opt()) {
        if (s->empty()) return std::nullopt;
        std::uint64_t parsed = 0;
        auto [ptr, ec] = std::from_chars(s->data(), s->data() + s->size(), parsed);
        if (ec == std::errc() && ptr == s->data() + s->size()) {
            return parsed;
        }
    }
    return std::nullopt;
}

} // namespace

std::string_view search_pattern(const Json& args) {
    return first_str(args, {"pattern", "query"});
}

std::uint64_t sleep_duration_secs(const Json& args) {
    const Json* v = args.get("seconds");
    if (!v) v = args.get("duration");
    if (!v) v = args.get("duration_seconds");
    std::uint64_t raw = (v ? parse_secs_value(*v) : std::nullopt).value_or(SLEEP_DEFAULT_SECS);
    return std::clamp(raw, SLEEP_MIN_SECS, SLEEP_MAX_SECS);
}

std::string preview_tool_args(std::string_view name, const Json& args) {
    if (name == tool_names::TOOL_READ_FILE ||
        name == tool_names::TOOL_WRITE_FILE ||
        name == tool_names::TOOL_REPLACE) {
        return std::string(path_arg(args));
    }
    if (name == tool_names::TOOL_RUN_COMMAND) {
        return clip(command_arg(args), COMMAND_PREVIEW_BUDGET);
    }
    if (name == tool_names::TOOL_GREP_SEARCH) {
        return std::string(search_pattern(args));
    }
    if (name == tool_names::TOOL_GLOB) {
        return std::string(glob_pattern(args));
    }
    if (name == tool_names::TOOL_SLEEP) {
        return std::to_string(sleep_duration_secs(args)) + "s";
    }
    return clip(args.dump(), GENERIC_PREVIEW_BUDGET);
}

std::string preview_tool_call(std::string_view name, const Json& args) {
    std::string body;
    if (name == tool_names::TOOL_GREP_SEARCH) {
        if (const Json* p = args.get("path"); p && p->is_string()) {
            body = std::string(search_pattern(args)) + " in " + p->as_string();
        } else {
            body = std::string(search_pattern(args));
        }
    } else if (name == tool_names::TOOL_GLOB) {
        body = std::string(glob_pattern(args));
    } else if (name == tool_names::TOOL_READ_FILE ||
               name == tool_names::TOOL_WRITE_FILE ||
               name == tool_names::TOOL_REPLACE) {
        body = std::string(path_arg(args));
    } else if (name == tool_names::TOOL_RUN_COMMAND) {
        body = clip(command_arg(args), DECORATED_BUDGET);
    } else if (name == tool_names::TOOL_CREATE_PLAN) {
        body = "plan_markdown: " + std::to_string(byte_len(args.get("plan_markdown"))) + " chars";
    } else if (name == tool_names::TOOL_DELEGATE_TASK) {
        std::string_view agent = delegate_agent(args);
        std::string_view tid = first_str(args, {"task_id"});
        if (tid.empty()) {
            body = "agent: " + std::string(agent);
        } else {
            body = "agent: " + std::string(agent) + ", task_id: " + std::string(tid);
        }
    } else {
        return std::string(name) + "(" + clip(args.dump(), DECORATED_BUDGET) + ")";
    }
    return std::string(name) + "(" + body + ")";
}

std::string full_tool_args(std::string_view name, const Json& args) {
    if (name == tool_names::TOOL_WRITE_FILE) {
        if (const Json* p = args.get("path"); p && p->is_string()) {
            return p->as_string() + " (content: " +
                   std::to_string(byte_len(args.get("content"))) + " bytes)";
        }
        return args.dump();
    }
    if (name == tool_names::TOOL_REPLACE) {
        if (const Json* p = args.get("path"); p && p->is_string()) {
            return p->as_string() + " (replace: " +
                   std::to_string(byte_len(args.get("old_str"))) + "b -> " +
                   std::to_string(byte_len(args.get("new_str"))) + "b)";
        }
        return args.dump();
    }
    if (name == tool_names::TOOL_READ_FILE) {
        if (const Json* p = args.get("path"); p && p->is_string()) {
            return p->as_string();
        }
        return args.dump();
    }
    if (name == tool_names::TOOL_RUN_COMMAND) {
        return std::string(command_arg(args));
    }
    if (name == tool_names::TOOL_GREP_SEARCH) {
        std::string_view pat = search_pattern(args);
        std::string_view path = path_arg(args);
        if (path.empty()) return "query=\"" + std::string(pat) + "\"";
        return "query=\"" + std::string(pat) + "\", path=\"" + std::string(path) + "\"";
    }
    if (name == tool_names::TOOL_GLOB) {
        return std::string(glob_pattern(args));
    }
    if (name == tool_names::TOOL_DELEGATE_TASK) {
        return "agent=" + std::string(delegate_agent(args)) +
               ", task_id=" + std::string(first_str(args, {"task_id"})) +
               ", prompt=\"" + std::string(first_str(args, {"prompt"})) + "\"";
    }
    if (agents::validation::is_leave_verdict_tool(name)) {
        return "verdict=" + std::string(first_str(args, {"verdict", "status", "decision"})) +
               ", comments=\"" + std::string(first_str(args, {"comments", "comment", "feedback"})) + "\"";
    }
    if (name == tool_names::TOOL_SLEEP) {
        std::uint64_t secs = sleep_duration_secs(args);
        std::string_view reason = first_str(args, {"reason"});
        if (reason.empty()) return "seconds=" + std::to_string(secs);
        return "seconds=" + std::to_string(secs) + ", reason=\"" + std::string(reason) + "\"";
    }
    return args.dump();
}

} // namespace marmel::tool_args

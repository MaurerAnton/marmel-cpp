// SPDX-License-Identifier: AGPL-3.0-only
// JIT Agent Architect (PromptBuilder): synthesizes tailored task blueprints,
// validation briefs, tool allowlists, and .marmel/prompts/<task_id>.md files.
// Rust origin: src/agents/prompt_builder.rs.

#include "marmel/agents/prompt_builder.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "marmel/agents/catalog.hpp"
#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/json.hpp"
#include "marmel/llm/client.hpp"
#include "marmel/markers.hpp"
#include "marmel/orchestrator/pool.hpp"
#include "marmel/plan_parse.hpp"
#include "marmel/prompts.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"
#include "marmel/types.hpp"

namespace marmel::agents {

namespace {

inline constexpr std::string_view VALIDATION_SKIP_FILE_SUFFIX = "-validation-skip.md";
inline constexpr std::string_view VALIDATION_SKIP_REASON =
    "Plan directive (no-validate): validation not required";

std::vector<std::string_view> split_lines_view(std::string_view text) {
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n') {
            std::size_t end = i;
            if (end > start && text[end - 1] == '\r') {
                --end;
            }
            lines.push_back(text.substr(start, end - start));
            start = i + 1;
        }
    }
    if (start < text.size()) {
        std::size_t end = text.size();
        if (end > start && text[end - 1] == '\r') {
            --end;
        }
        lines.push_back(text.substr(start, end - start));
    }
    return lines;
}

std::string_view trim_quotes_view(std::string_view s) noexcept {
    while (!s.empty() && s.front() == '"') {
        s.remove_prefix(1);
    }
    while (!s.empty() && s.back() == '"') {
        s.remove_suffix(1);
    }
    return s;
}

std::string escape_yaml_quotes(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char ch : s) {
        if (ch == '"') {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    return out;
}

std::optional<std::string> read_file_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return std::nullopt;
    }
    std::ostringstream oss;
    oss << in.rdbuf();
    if (in.bad()) {
        return std::nullopt;
    }
    return oss.str();
}

bool write_file_text(const std::filesystem::path& path,
                     std::string_view content,
                     std::string* err_out = nullptr) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        if (err_out) {
            *err_out = "failed to open " + path.string() + " for writing";
        }
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out.good()) {
        if (err_out) {
            *err_out = "failed to write to " + path.string();
        }
        return false;
    }
    return true;
}

bool contains_string(const std::vector<std::string>& vec, std::string_view value) {
    return std::any_of(vec.begin(), vec.end(),
                       [&](const std::string& item) { return item == value; });
}

void push_unique(std::vector<std::string>& vec, std::string value) {
    if (!contains_string(vec, value)) {
        vec.push_back(std::move(value));
    }
}

std::string format_agents_for_planner(const Catalog& catalog, const config::Config& cfg) {
    std::ostringstream out;
    out << "## Available Agent Archetypes & Tool Capabilities (from ARCHETYPES.md & defaults)\n";

    for (const auto& [arch_id, arch] : catalog.archetypes()) {
        out << "- **`" << arch_id << "`** (" << arch.name << "): " << arch.description << "\n";

        std::vector<std::string> operational_tools;
        for (const auto& tool : arch.tools) {
            if (tool == tool_names::TOOL_REBIRTH || tool == tool_names::TOOL_REPLY_TO_ARBITRATOR) {
                continue;
            }
            operational_tools.push_back("`" + tool + "`");
        }
        if (!operational_tools.empty()) {
            out << "  - Built-in tools: ";
            for (std::size_t i = 0; i < operational_tools.size(); ++i) {
                if (i > 0) out << ", ";
                out << operational_tools[i];
            }
            out << "\n";
        }

        const auto mcp_servers = cfg.effective_specialist_mcp_servers(arch_id);
        const auto allowed_mcp = harness::allowed_mcp_tools(mcp_servers);
        if (!allowed_mcp.empty()) {
            out << "  - Allowed MCP tools: ";
            for (std::size_t i = 0; i < allowed_mcp.size(); ++i) {
                if (i > 0) out << ", ";
                out << "`" << allowed_mcp[i].qualified_name() << "`";
            }
            out << "\n";
        }
    }
    return out.str();
}

std::string build_validation_brief_markdown(std::string_view task_id_str,
                                            std::string_view description) {
    const std::string created_at = async::utc_now_rfc3339();
    const std::string escaped_desc = escape_yaml_quotes(description);

    std::ostringstream oss;
    oss << "---\n"
        << "role_name: \"validator\"\n"
        << "task_id: \"" << task_id_str << "\"\n"
        << "target_brief: \"" << escaped_desc << "\"\n"
        << "created_at: \"" << created_at << "\"\n"
        << "allowed_tools:\n"
        << "  - \"read_file\"\n"
        << "  - \"grep_search\"\n"
        << "  - \"glob\"\n"
        << "  - \"run_command\"\n"
        << "  - \"leave_verdict\"\n"
        << "  - \"rebirth\"\n"
        << "---\n\n"
        << "# Independent Quality Verification for " << task_id_str << "\n\n"
        << "**Mission:** Independently audit the deliverable for task `" << task_id_str << "`.\n"
        << "**Brief:** " << description << "\n\n"
        << "## Verification Protocol:\n"
        << "1. Inspect created or modified files to verify correctness and conformance. Keep inspection targeted and concise (aim for 2–5 inspection tool calls; avoid exhaustive codebase exploration).\n"
        << "2. Do NOT re-run full test suites if the specialist deliverable already includes passing test output and your code inspection confirms the changes; only run a targeted check if evidence is missing or contradictory.\n"
        << "3. Conclude promptly by calling `leave_verdict(verdict=\"APPROVED\" | \"REJECTED\", comments=\"...\")`.\n";
    return oss.str();
}

void apply_validation_policy(AgentBlueprint& bp,
                             std::string_view task_brief,
                             std::optional<std::string_view> task_id,
                             plan_parse::ValidationDirective directive) {
    const bool role_exempt = (bp.base_agent == Agent::Planner || bp.base_agent == Agent::Validator);
    if (directive == plan_parse::ValidationDirective::NoValidate) {
        bp.no_validate = true;
        bp.validation_brief.reset();
        return;
    }
    bp.no_validate = false;
    if (role_exempt) {
        bp.validation_brief.reset();
        return;
    }
    const std::string tid = task_id.has_value() ? std::string(*task_id) : std::string{};
    bp.validation_brief = build_validation_brief_markdown(tid, task_brief);
}

std::string serialize_blueprint(const AgentBlueprint& bp, std::string_view task_id_str) {
    const std::string created_at = async::utc_now_rfc3339();
    const std::string reasoning =
        (bp.reasoning.has_value() && !text_util::trim(*bp.reasoning).empty())
            ? *bp.reasoning
            : ("Synthesized specialist blueprint based on archetype `" +
               std::string(agent_as_str(bp.base_agent)) + "` and task keywords");

    std::ostringstream oss;
    oss << "---\n"
        << "role_name: \"" << bp.role_name << "\"\n"
        << "base_agent: \"" << agent_as_str(bp.base_agent) << "\"\n"
        << "task_id: \"" << escape_yaml_quotes(task_id_str) << "\"\n"
        << "created_at: \"" << created_at << "\"\n"
        << "reasoning: \"" << escape_yaml_quotes(reasoning) << "\"\n"
        << "selected_skills:";
    if (bp.skills.empty()) {
        oss << "\n";
    } else {
        oss << "\n";
        for (const auto& s : bp.skills) {
            oss << "  - \"" << s << "\"\n";
        }
    }
    oss << "allowed_tools:";
    if (bp.allowed_tools.empty()) {
        oss << "\n";
    } else {
        oss << "\n";
        for (const auto& t : bp.allowed_tools) {
            oss << "  - \"" << t << "\"\n";
        }
    }
    oss << "---\n\n" << bp.system_prompt;
    return oss.str();
}

std::optional<std::string> validation_prompt_file_name(std::string_view raw_task_id) {
    const std::string_view norm = task_id::normalize_task_id_ref(raw_task_id);
    auto res = task_id::validate_task_id(norm);
    if (!res.is_ok()) {
        return std::nullopt;
    }
    return std::string(*res.ok) + "-validation.md";
}

std::optional<std::string> validation_skip_file_name(std::string_view raw_task_id) {
    const std::string_view norm = task_id::normalize_task_id_ref(raw_task_id);
    auto res = task_id::validate_task_id(norm);
    if (!res.is_ok()) {
        return std::nullopt;
    }
    return std::string(*res.ok) + std::string(VALIDATION_SKIP_FILE_SUFFIX);
}

std::string extract_json_payload(std::string_view raw) {
    std::string_view trimmed = text_util::trim(raw);
    if (trimmed.rfind("```json", 0) == 0) {
        trimmed.remove_prefix(7);
        while (!trimmed.empty() && trimmed.back() == '`') {
            trimmed.remove_suffix(1);
        }
        return std::string(text_util::trim(trimmed));
    }
    if (trimmed.rfind("```", 0) == 0) {
        trimmed.remove_prefix(3);
        while (!trimmed.empty() && trimmed.back() == '`') {
            trimmed.remove_suffix(1);
        }
        return std::string(text_util::trim(trimmed));
    }
    const std::size_t start = trimmed.find('{');
    const std::size_t end = trimmed.rfind('}');
    if (start != std::string_view::npos && end != std::string_view::npos && end >= start) {
        return std::string(trimmed.substr(start, end - start + 1));
    }
    return std::string(trimmed);
}

bool extract_string_vec(const Json& obj, std::string_view key, std::vector<std::string>& out) {
    const std::string k(key);
    const Json* field = obj.get(k);
    if (!field || !field->is_array()) {
        return false;
    }
    out.clear();
    out.reserve(field->as_array().size());
    for (const auto& item : field->as_array()) {
        auto sv = item.as_str_opt();
        if (!sv.has_value()) {
            return false;
        }
        out.emplace_back(*sv);
    }
    return true;
}

} // namespace

std::optional<AgentBlueprint> AgentBlueprint::parse_from_markdown(std::string_view markdown,
                                                                  std::string* err_out) {
    const std::string_view trimmed = text_util::trim(markdown);

    if (trimmed.rfind("---", 0) == 0) {
        const std::string_view stripped = trimmed.substr(3);
        const std::size_t end_idx = stripped.find("---");
        if (end_idx != std::string_view::npos) {
            const std::string_view frontmatter = stripped.substr(0, end_idx);
            const std::string_view body = text_util::trim(stripped.substr(end_idx + 3));

            AgentBlueprint bp;
            bp.role_name = "custom_specialist";
            bp.base_agent = Agent::Coder;
            bp.system_prompt = std::string(body);
            bp.raw_markdown = std::string(markdown);

            std::optional<std::string> explicit_base_agent;
            int current_list = 0; // 1 = skills, 2 = tools

            for (std::string_view line : split_lines_view(frontmatter)) {
                std::string_view l = text_util::trim(line);
                if (l.empty()) {
                    continue;
                }
                if (current_list != 0) {
                    if (l.front() == '-' || l.front() == '*') {
                        std::size_t pos = 0;
                        while (pos < l.size() && (l[pos] == '-' || l[pos] == '*' || l[pos] == ' ')) {
                            ++pos;
                        }
                        const std::string_view item =
                            trim_quotes_view(text_util::trim(l.substr(pos)));
                        if (!item.empty()) {
                            if (current_list == 1) {
                                bp.skills.emplace_back(item);
                            } else {
                                bp.allowed_tools.emplace_back(item);
                            }
                        }
                        continue;
                    } else if (l.find(':') == std::string_view::npos) {
                        const std::string_view item = trim_quotes_view(text_util::trim(l));
                        if (!item.empty()) {
                            if (current_list == 1) {
                                bp.skills.emplace_back(item);
                            } else {
                                bp.allowed_tools.emplace_back(item);
                            }
                        }
                        continue;
                    } else {
                        current_list = 0;
                    }
                }

                const std::size_t colon = l.find(':');
                if (colon != std::string_view::npos) {
                    const std::string key = text_util::to_ascii_lower(text_util::trim(l.substr(0, colon)));
                    const std::string_view val = trim_quotes_view(text_util::trim(l.substr(colon + 1)));
                    if (key == "role_name") {
                        if (!val.empty()) {
                            bp.role_name = std::string(val);
                        }
                    } else if (key == "base_agent") {
                        if (!val.empty()) {
                            explicit_base_agent = std::string(val);
                        }
                    } else if (key == "reasoning") {
                        if (!val.empty()) {
                            bp.reasoning = std::string(val);
                        }
                    } else if (key == "selected_skills") {
                        current_list = 1;
                    } else if (key == "allowed_tools") {
                        current_list = 2;
                    }
                }
            }

            if (explicit_base_agent.has_value()) {
                bp.base_agent = agent_from_str(*explicit_base_agent).value_or(Agent::Coder);
            } else if (auto direct = agent_from_str(bp.role_name)) {
                bp.base_agent = *direct;
            } else if (bp.role_name.size() > 11 &&
                       bp.role_name.compare(bp.role_name.size() - 11, 11, "_specialist") == 0) {
                const std::string_view prefix =
                    std::string_view(bp.role_name).substr(0, bp.role_name.size() - 11);
                bp.base_agent = agent_from_str(prefix).value_or(Agent::Coder);
            }
            return bp;
        }
    }

    // Fallback: scan for inline tool directives such as
    // `- **ALLOWED TOOLS:** You are granted access to: ...` or `- Tools available: ...`
    std::vector<std::string> allowed_tools;
    const auto default_tool_defs = types::ToolDef::default_tools();

    for (std::string_view line : split_lines_view(markdown)) {
        const std::string lower = text_util::to_ascii_lower(line);
        if (lower.find("allowed tools") != std::string::npos ||
            lower.find("tools available") != std::string::npos) {
            std::size_t start = 0;
            for (std::size_t i = 0; i <= line.size(); ++i) {
                if (i == line.size() || line[i] == '`') {
                    std::string_view part = text_util::trim(line.substr(start, i - start));
                    while (!part.empty() &&
                           (part.front() == ',' || part.front() == ' ' ||
                            part.front() == '.' || part.front() == '`')) {
                        part.remove_prefix(1);
                    }
                    while (!part.empty() &&
                           (part.back() == ',' || part.back() == ' ' ||
                            part.back() == '.' || part.back() == '`')) {
                        part.remove_suffix(1);
                    }
                    if (!part.empty() && part.find(' ') == std::string_view::npos) {
                        const std::string token(part);
                        const std::string normalized = harness::normalize_tool_name(token);
                        bool known = false;
                        for (const auto& def : default_tool_defs) {
                            if (def.function.name == normalized || def.function.name == token) {
                                known = true;
                                break;
                            }
                        }
                        if (known && !contains_string(allowed_tools, token)) {
                            allowed_tools.push_back(token);
                        }
                    }
                    start = i + 1;
                }
            }
        }
    }

    if (!allowed_tools.empty()) {
        AgentBlueprint bp;
        bp.role_name = "custom_specialist";
        bp.base_agent = Agent::Coder;
        bp.allowed_tools = std::move(allowed_tools);
        bp.system_prompt = std::string(markdown);
        bp.raw_markdown = std::string(markdown);
        return bp;
    }

    if (err_out) {
        *err_out = "invalid prompt format: missing frontmatter or tool specification";
    }
    return std::nullopt;
}

std::string AgentBlueprint::to_markdown() const {
    return serialize_blueprint(*this, {});
}

AgentBlueprint PromptBuilder::build_offline_blueprint(Agent base_agent,
                                                       std::string_view task_brief,
                                                       std::optional<std::string_view> task_id,
                                                       plan_parse::ValidationDirective directive,
                                                       const Catalog& catalog,
                                                       const config::Config& cfg) {
    AgentBlueprint bp;
    bp.base_agent = base_agent;

    const auto servers = cfg.effective_specialist_mcp_servers(agent_as_str(base_agent));
    const std::string mcp_block = prompts::format_mcp_prompt_block(cfg, servers);

    if (base_agent == Agent::Planner) {
        bp.role_name = "planner";
        std::string system_prompt = prompts::planner_prompt();
        system_prompt.append("\n\n");
        system_prompt.append(format_agents_for_planner(catalog, cfg));
        system_prompt.append("\n\n");
        system_prompt.append(prompts::format_environment_block());

        std::vector<std::string> allowed_tools = {
            std::string(tool_names::TOOL_READ_FILE),
            std::string(tool_names::TOOL_GREP_SEARCH),
            std::string(tool_names::TOOL_GLOB),
            std::string(tool_names::TOOL_CREATE_PLAN),
            std::string(tool_names::TOOL_REBIRTH),
        };
        for (const auto& mcp_tool : harness::allowed_mcp_tools(servers)) {
            push_unique(allowed_tools, mcp_tool.qualified_name());
        }
        if (!mcp_block.empty()) {
            system_prompt.append(mcp_block);
        }

        bp.allowed_tools = std::move(allowed_tools);
        bp.system_prompt = std::move(system_prompt);
        apply_validation_policy(bp, task_brief, task_id, directive);
        return bp;
    }

    const AgentArchetype* archetype = catalog.find_archetype(agent_as_str(base_agent));
    const std::string prompt_lower = text_util::to_ascii_lower(task_brief);

    std::vector<std::string> selected_skills;
    if (archetype != nullptr) {
        for (const auto& skill_id : archetype->skills) {
            push_unique(selected_skills, skill_id);
        }
    }

    auto has_keyword = [&](std::initializer_list<std::string_view> keywords) {
        return std::any_of(keywords.begin(), keywords.end(),
                           [&](std::string_view kw) { return prompt_lower.find(kw) != std::string::npos; });
    };

    const bool is_debug = has_keyword({"bug", "crash", "error", "panic", "segfault", "fault", "fix"});
    const bool is_testing = has_keyword({"test", "verify", "assert", "coverage"});
    const bool is_research = has_keyword({"research", "search", "find", "document", "spec"});
    const bool is_coding = has_keyword({"code", "implement", "refactor", "create", "write"});

    if (is_debug && !contains_string(selected_skills, "debugging")) {
        selected_skills.emplace_back("debugging");
    }
    if (is_testing && !contains_string(selected_skills, "testing")) {
        selected_skills.emplace_back("testing");
    }
    if (is_research && !contains_string(selected_skills, "research")) {
        selected_skills.emplace_back("research");
    }
    if (is_coding && !contains_string(selected_skills, "clean_code")) {
        selected_skills.emplace_back("clean_code");
    }
    if (selected_skills.empty()) {
        selected_skills.emplace_back("clean_code");
    }

    std::vector<std::string> allowed_tools;
    if (archetype != nullptr) {
        for (const auto& tool : archetype->tools) {
            push_unique(allowed_tools, tool);
        }
    }
    for (const auto& skill_id : selected_skills) {
        if (const Skill* skill = catalog.find_skill(skill_id)) {
            for (const auto& tool : skill->tools) {
                push_unique(allowed_tools, tool);
            }
        }
    }
    if (!contains_string(allowed_tools, tool_names::TOOL_REBIRTH)) {
        allowed_tools.emplace_back(tool_names::TOOL_REBIRTH);
    }
    for (const auto& mcp_tool : harness::allowed_mcp_tools(servers)) {
        push_unique(allowed_tools, mcp_tool.qualified_name());
    }

    const std::string role_name = std::string(agent_as_str(base_agent)) + "_specialist";
    std::ostringstream sp;
    sp << "# Marmel: " << role_name << "\n\n"
       << "**Mission:** You are a dynamically synthesized specialist dedicated to executing the delegated task with surgical precision.\n\n"
       << text_util::trim(agent_system_prompt(base_agent)) << "\n\n"
       << "## Active Domain Skills\n";
    for (const auto& skill_id : selected_skills) {
        if (const Skill* skill = catalog.find_skill(skill_id)) {
            sp << "### Skill: " << skill->name << "\n" << skill->body << "\n\n";
        }
    }
    sp << "## Strict Operational Discipline\n";
    sp << "- **ALLOWED TOOLS:** You are granted access to: `";
    for (std::size_t i = 0; i < allowed_tools.size(); ++i) {
        if (i > 0) sp << "`, `";
        sp << allowed_tools[i];
    }
    sp << "`.\n";
    sp << "- **TASK SCOPE:** Execute ONLY the assigned task. Do NOT take over planning or subsequent tasks.\n";
    sp << "- **ZERO HALLUCINATION:** Inspect real code and verify actual command outputs.\n";
    sp << "- **TERMINAL MARKERS:** Always conclude with `" << markers::MARKER_COMPLETE
       << "` upon successful completion, or `" << markers::MARKER_FAILED << ": <reason>` if impossible.\n";
    sp << "- **LANGUAGE:** You MUST respond and deliver in English only.\n";
    if (!mcp_block.empty()) {
        sp << mcp_block;
    }

    bp.role_name = role_name;
    bp.skills = std::move(selected_skills);
    bp.allowed_tools = std::move(allowed_tools);
    bp.system_prompt = sp.str();
    apply_validation_policy(bp, task_brief, task_id, directive);
    return bp;
}

AgentBlueprint PromptBuilder::build_blueprint_llm(Agent base_agent,
                                                  std::string_view task_brief,
                                                  std::optional<std::string_view> task_id,
                                                  plan_parse::ValidationDirective directive,
                                                  const Catalog& catalog,
                                                  const config::Config& cfg,
                                                  const async::CancelToken* cancel,
                                                  const std::vector<std::string>& context_snippets) {
    if (base_agent == Agent::Planner || is_test_runner()) {
        return build_offline_blueprint(base_agent, task_brief, task_id, directive, catalog, cfg);
    }
    if (cancel != nullptr && cancel->is_cancelled()) {
        return build_offline_blueprint(base_agent, task_brief, task_id, directive, catalog, cfg);
    }

    const auto servers = cfg.effective_specialist_mcp_servers(agent_as_str(base_agent));
    const std::string mcp_block = prompts::format_mcp_prompt_block(cfg, servers);

    std::string snippets_text;
    if (context_snippets.empty()) {
        snippets_text = "None provided";
    } else {
        for (std::size_t i = 0; i < context_snippets.size(); ++i) {
            if (i > 0) snippets_text += "\n---\n";
            snippets_text += context_snippets[i];
        }
    }

    std::ostringstream user_prompt;
    user_prompt << "### Incoming Delegation Request\n"
                << "- **Task ID:** "
                << (task_id.has_value() ? std::string(*task_id) : std::string("unassigned")) << "\n"
                << "- **Agent Archetype Hint:** " << agent_as_str(base_agent) << "\n"
                << "- **Task Brief:**\n" << task_brief << "\n\n"
                << "- **Context Snippets:**\n" << snippets_text << "\n\n"
                << catalog.render_catalog_summary()
                << mcp_block;

    types::ChatRequest chat_req;
    chat_req.model = cfg.model;
    chat_req.messages = {
        types::Message::system(prompts::prompt_builder_prompt()),
        types::Message::user(user_prompt.str()),
    };
    chat_req.temperature = 0.1f;
    chat_req.stream = false;
    chat_req.enable_thinking = false;

    llm::ChatClient client = llm::ChatClient::from_config(cfg);

    orchestrator::pool::CallContext call_ctx;
    call_ctx.call_class = orchestrator::pool::CallClass::PromptArchitect;
    call_ctx.agent = base_agent;
    if (task_id.has_value()) {
        call_ctx.task_id = std::string(*task_id);
    }
    orchestrator::pool::ScopedCallContext call_scope(call_ctx);

    std::string raw_response;
    auto result = client.chat_stream(
        chat_req,
        [&](std::string_view chunk) {
            raw_response.append(chunk);
            return true;
        },
        cancel);

    if (!result.is_ok() || !result.reply.has_value() || !result.reply->is_success()) {
        async::log_warn("agents.prompt_builder",
                        "Dynamic prompt synthesis via LLM failed, using offline synthesizer");
        return build_offline_blueprint(base_agent, task_brief, task_id, directive, catalog, cfg);
    }

    std::string raw_text;
    const std::string_view content_trim = text_util::trim(result.reply->content);
    const std::string_view raw_trim = text_util::trim(result.reply->raw);
    const std::string_view resp_trim = text_util::trim(raw_response);
    if (!content_trim.empty()) {
        raw_text = std::string(content_trim);
    } else if (!raw_trim.empty()) {
        raw_text = std::string(raw_trim);
    } else {
        raw_text = std::string(resp_trim);
    }

    const std::string json_text = extract_json_payload(raw_text);
    auto parsed_json = Json::try_parse(json_text);
    if (!parsed_json.has_value() || !parsed_json->is_object()) {
        async::log_warn("agents.prompt_builder",
                        "Failed to parse architect JSON output, using offline synthesizer");
        return build_offline_blueprint(base_agent, task_brief, task_id, directive, catalog, cfg);
    }

    const Json& obj = *parsed_json;
    const Json* role_field = obj.get("role_name");
    const Json* reasoning_field = obj.get("reasoning");
    const Json* system_field = obj.get("system_prompt");
    const auto role_sv = role_field ? role_field->as_str_opt() : std::nullopt;
    const auto reasoning_sv = reasoning_field ? reasoning_field->as_str_opt() : std::nullopt;
    const auto system_sv = system_field ? system_field->as_str_opt() : std::nullopt;

    std::vector<std::string> parsed_skills;
    std::vector<std::string> parsed_tools;
    if (!role_sv.has_value() || !reasoning_sv.has_value() || !system_sv.has_value() ||
        !extract_string_vec(obj, "selected_skills", parsed_skills) ||
        !extract_string_vec(obj, "allowed_tools", parsed_tools)) {
        async::log_warn("agents.prompt_builder",
                        "Invalid architect JSON output schema, using offline synthesizer");
        return build_offline_blueprint(base_agent, task_brief, task_id, directive, catalog, cfg);
    }

    if (!contains_string(parsed_tools, tool_names::TOOL_REBIRTH)) {
        parsed_tools.emplace_back(tool_names::TOOL_REBIRTH);
    }

    AgentBlueprint bp;
    bp.role_name = std::string(*role_sv);
    bp.base_agent = base_agent;
    bp.skills = std::move(parsed_skills);
    bp.allowed_tools = std::move(parsed_tools);
    bp.reasoning = std::string(*reasoning_sv);
    bp.system_prompt = std::string(*system_sv);
    apply_validation_policy(bp, task_brief, task_id, directive);
    return bp;
}

void PromptBuilder::pregenerate_for_plan_offline(std::string_view plan_markdown,
                                                 const Catalog& catalog,
                                                 const std::filesystem::path& prompts_dir) {
    std::error_code ec;
    std::filesystem::create_directories(prompts_dir, ec);

    const config::Config cfg = config::get_active().value_or(config::Config{});
    const auto tasks = plan_parse::parse_tasks(plan_markdown);

    for (const auto& task : tasks) {
        if (!task.is_pending() || !task.task_id.has_value()) {
            continue;
        }
        const std::string& tid = *task.task_id;
        Agent agent = Agent::Coder;
        if (task.role_hint.has_value()) {
            agent = agent_from_str(*task.role_hint).value_or(Agent::Coder);
        }
        const std::string_view brief = task.description_without_role_hint();

        AgentBlueprint worker_bp = build_offline_blueprint(
            agent, brief, tid, task.validation_directive, catalog, cfg);

        std::string save_err;
        if (!save_blueprint(prompts_dir, tid, worker_bp, &save_err)) {
            async::log_warn("agents.prompt_builder",
                            "Failed to persist synthesized prompt for task `" + tid + "`: " + save_err);
        }
    }
}

std::optional<AgentBlueprint> PromptBuilder::load_saved_blueprint(
    const std::filesystem::path& prompts_dir,
    std::string_view task_id_raw) {
    const std::string_view norm = task_id::normalize_task_id_ref(task_id_raw);
    auto valid = task_id::validate_task_id(norm);
    if (!valid.is_ok()) {
        return std::nullopt;
    }
    const auto path = prompts_dir / (std::string(*valid.ok) + ".md");
    auto raw = read_file_text(path);
    if (!raw.has_value()) {
        return std::nullopt;
    }
    return AgentBlueprint::parse_from_markdown(*raw);
}

bool PromptBuilder::save_blueprint(const std::filesystem::path& prompts_dir,
                                   std::string_view task_id_raw,
                                   const AgentBlueprint& bp,
                                   std::string* err_out) {
    const std::string_view norm = task_id::normalize_task_id_ref(task_id_raw);
    auto valid = task_id::validate_task_id(norm);
    if (!valid.is_ok()) {
        const std::string msg = std::string("Rejected task id `") + std::string(task_id_raw) +
                                "` while persisting synthesized prompt for role `" +
                                bp.role_name + "`: " +
                                (valid.err.has_value() ? valid.err->message() : "invalid");
        async::log_warn("agents.prompt_builder", msg);
        if (err_out) {
            *err_out = msg;
        }
        return false;
    }
    const std::string stem(*valid.ok);

    std::error_code ec;
    std::filesystem::create_directories(prompts_dir, ec);

    const std::string filename = stem + ".md";
    if (filename.find('/') != std::string::npos || filename.find('\\') != std::string::npos) {
        const std::string msg =
            "Refusing to persist synthesized prompt as `" + filename +
            "`: resolved filename is not a single path segment";
        async::log_warn("agents.prompt_builder", msg);
        if (err_out) {
            *err_out = msg;
        }
        return false;
    }
    const auto dest = prompts_dir / filename;
    const std::string content = serialize_blueprint(bp, stem);
    std::string write_err;
    if (!write_file_text(dest, content, &write_err)) {
        if (err_out) {
            *err_out = write_err;
        }
        return false;
    }

    if (bp.no_validate) {
        // Delete any stale validation brief first (fail closed if deletion fails).
        if (auto brief_name = validation_prompt_file_name(stem)) {
            const auto brief_path = prompts_dir / *brief_name;
            std::error_code del_ec;
            std::filesystem::remove(brief_path, del_ec);
            if (del_ec && del_ec != std::errc::no_such_file_or_directory) {
                const std::string msg = "Failed to delete stale validation brief " +
                                        brief_path.string() + ": " + del_ec.message();
                async::log_error("agents.prompt_builder", msg);
                if (err_out) {
                    *err_out = msg;
                }
                return false;
            }
        }
        if (auto skip_name = validation_skip_file_name(stem)) {
            const auto skip_path = prompts_dir / *skip_name;
            std::string skip_err;
            if (!write_file_text(skip_path, std::string(VALIDATION_SKIP_REASON) + "\n", &skip_err)) {
                async::log_warn("agents.prompt_builder",
                                "Failed to write validation skip record for task `" + stem +
                                    "`: " + skip_err);
            }
        }
    } else if (bp.validation_brief.has_value() &&
               !text_util::trim(*bp.validation_brief).empty()) {
        if (auto skip_name = validation_skip_file_name(stem)) {
            const auto skip_path = prompts_dir / *skip_name;
            std::error_code rm_ec;
            std::filesystem::remove(skip_path, rm_ec);
        }
        if (auto brief_name = validation_prompt_file_name(stem)) {
            const auto brief_path = prompts_dir / *brief_name;
            std::string val_err;
            if (!write_file_text(brief_path, *bp.validation_brief, &val_err)) {
                async::log_warn("agents.prompt_builder",
                                "Failed to write validation prompt for task `" + stem +
                                    "`: " + val_err);
                if (err_out) {
                    *err_out = val_err;
                }
                return false;
            }
        }
    }

    return true;
}

bool PromptBuilder::record_adhoc_no_validation(const std::filesystem::path& prompts_dir,
                                               std::string_view task_id_raw,
                                               std::string_view reason,
                                               std::string* err_out) {
    const std::string_view norm = task_id::normalize_task_id_ref(task_id_raw);
    auto valid = task_id::validate_task_id(norm);
    if (!valid.is_ok()) {
        if (err_out) {
            *err_out = "invalid task id `" + std::string(task_id_raw) + "`";
        }
        return false;
    }
    const std::string stem(*valid.ok);
    std::error_code ec;
    std::filesystem::create_directories(prompts_dir, ec);

    if (auto brief_name = validation_prompt_file_name(stem)) {
        const auto brief_path = prompts_dir / *brief_name;
        std::error_code del_ec;
        std::filesystem::remove(brief_path, del_ec);
        if (del_ec && del_ec != std::errc::no_such_file_or_directory) {
            if (err_out) {
                *err_out = "Failed to remove stale validation brief " + brief_path.string() +
                           ": " + del_ec.message();
            }
            return false;
        }
    }
    if (auto skip_name = validation_skip_file_name(stem)) {
        const auto skip_path = prompts_dir / *skip_name;
        const std::string body = reason.empty() ? std::string(VALIDATION_SKIP_REASON)
                                                : std::string(reason);
        return write_file_text(skip_path, body + "\n", err_out);
    }
    return false;
}

} // namespace marmel::agents

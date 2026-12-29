// SPDX-License-Identifier: AGPL-3.0-only
// Dynamic Skill & Archetype Catalog: built-in skills, custom skills/ YAML
// frontmatter discovery, ARCHETYPES.md parsing, and nested AGENTS.md /
// CLAUDE.md / GEMINI.md project instructions.
// Rust origin: src/agents/catalog.rs.

#include "marmel/agents/catalog.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/config.hpp"
#include "marmel/prompts.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"
#include "marmel/types.hpp"

namespace marmel::agents {

namespace {

inline constexpr std::string_view ARCHETYPES_FILE = "ARCHETYPES.md";
inline constexpr std::string_view AGENTS_FILE = "AGENTS.md";
inline constexpr std::array<std::string_view, 3> INSTRUCTION_FILES = {
    AGENTS_FILE, "CLAUDE.md", "GEMINI.md",
};
inline constexpr std::size_t MAX_NESTED_INSTRUCTIONS_BYTES = 8 * 1024;
inline constexpr std::size_t MAX_INSTRUCTIONS_BYTES = 32 * 1024;

std::optional<std::string> read_text_file(const std::filesystem::path& path) {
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

bool path_is_regular_file(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

bool path_is_directory(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_directory(path, ec);
}

std::optional<std::filesystem::path> instruction_file_in(const std::filesystem::path& dir) {
    for (auto name : INSTRUCTION_FILES) {
        auto candidate = dir / std::string(name);
        if (path_is_regular_file(candidate)) {
            return candidate;
        }
    }
    return std::nullopt;
}

std::string replace_crlf(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
            out.push_back('\n');
            ++i;
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

std::vector<std::string> split_lines(std::string_view text) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n') {
            std::size_t end = i;
            if (end > start && text[end - 1] == '\r') {
                --end;
            }
            lines.emplace_back(text.substr(start, end - start));
            start = i + 1;
        }
    }
    if (start < text.size()) {
        std::size_t end = text.size();
        if (end > start && text[end - 1] == '\r') {
            --end;
        }
        lines.emplace_back(text.substr(start, end - start));
    }
    return lines;
}

std::vector<std::string> split_comma_trimmed(std::string_view input) {
    std::vector<std::string> items;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= input.size(); ++i) {
        if (i == input.size() || input[i] == ',') {
            auto piece = text_util::trim(input.substr(start, i - start));
            if (!piece.empty()) {
                items.emplace_back(piece);
            }
            start = i + 1;
        }
    }
    return items;
}

Skill parse_skill_markdown_impl(std::string default_id,
                                std::string_view raw,
                                SkillSource source) {
    Skill skill;
    skill.id = default_id;
    skill.name = default_id;
    skill.source = source;

    const std::string_view trimmed = text_util::trim(raw);
    if (trimmed.rfind("---", 0) == 0) {
        std::string_view stripped = trimmed.substr(3);
        const std::size_t end_idx = stripped.find("---");
        if (end_idx != std::string_view::npos) {
            std::string_view frontmatter = stripped.substr(0, end_idx);
            skill.body = std::string(text_util::trim(stripped.substr(end_idx + 3)));

            bool in_tools = false;
            for (const auto& line : split_lines(frontmatter)) {
                std::string_view l = text_util::trim(line);
                if (l.empty()) {
                    continue;
                }
                if (in_tools) {
                    if (l.front() == '-' || l.front() == '*') {
                        std::size_t pos = 0;
                        while (pos < l.size() && (l[pos] == '-' || l[pos] == '*' || l[pos] == ' ')) {
                            ++pos;
                        }
                        auto tool = text_util::trim(l.substr(pos));
                        if (!tool.empty()) {
                            skill.tools.emplace_back(tool);
                        }
                        continue;
                    } else if (l.find(':') == std::string_view::npos) {
                        if (!l.empty()) {
                            skill.tools.emplace_back(l);
                        }
                        continue;
                    } else {
                        in_tools = false;
                    }
                }

                const std::size_t colon = l.find(':');
                if (colon != std::string_view::npos) {
                    std::string key = text_util::to_ascii_lower(text_util::trim(l.substr(0, colon)));
                    std::string_view val = text_util::trim(l.substr(colon + 1));
                    if (key == "id") {
                        if (!val.empty()) {
                            skill.id = std::string(val);
                        }
                    } else if (key == "name") {
                        if (!val.empty()) {
                            skill.name = std::string(val);
                        }
                    } else if (key == "description") {
                        skill.description = std::string(val);
                    } else if (key == "suggested_tools" || key == "tools") {
                        if (val.empty()) {
                            in_tools = true;
                        } else {
                            for (const auto& piece : split_comma_trimmed(val)) {
                                std::string_view t = text_util::trim(piece);
                                while (!t.empty() && (t.front() == '[' || t.front() == ']')) {
                                    t.remove_prefix(1);
                                }
                                while (!t.empty() && (t.back() == '[' || t.back() == ']')) {
                                    t.remove_suffix(1);
                                }
                                t = text_util::trim(t);
                                if (!t.empty()) {
                                    skill.tools.emplace_back(t);
                                }
                            }
                        }
                    }
                }
            }
            return skill;
        }
    }

    // Fallback: no YAML frontmatter. Extract first markdown header as name.
    for (const auto& line : split_lines(raw)) {
        std::string_view l = text_util::trim(line);
        if (!l.empty() && l.front() == '#') {
            std::size_t pos = 0;
            while (pos < l.size() && (l[pos] == '#' || l[pos] == ' ')) {
                ++pos;
            }
            skill.name = std::string(l.substr(pos));
            break;
        }
    }
    skill.body = std::string(raw);
    return skill;
}

struct ParsedArchetype {
    std::string id;
    AgentArchetype arch;
};

std::vector<ParsedArchetype> parse_archetypes_with_id(std::string_view raw, SkillSource source) {
    std::vector<ParsedArchetype> agents;
    std::string current_id;
    std::string current_name;
    std::string current_desc;
    std::vector<std::string> current_skills;
    std::vector<std::string> current_tools;

    auto finalize = [&]() {
        if (!current_id.empty()) {
            ParsedArchetype item;
            item.id = std::move(current_id);
            item.arch.name = current_name.empty() ? std::string("Custom Agent") : std::move(current_name);
            item.arch.description = std::move(current_desc);
            item.arch.skills = std::move(current_skills);
            item.arch.tools = std::move(current_tools);
            item.arch.source = source;
            agents.push_back(std::move(item));
        }
        current_id.clear();
        current_name.clear();
        current_desc.clear();
        current_skills.clear();
        current_tools.clear();
    };

    for (const auto& line : split_lines(raw)) {
        std::string_view l = text_util::trim(line);
        if (l.rfind("## ", 0) == 0 || l.rfind("### ", 0) == 0) {
            finalize();
            std::size_t pos = 0;
            while (pos < l.size() && l[pos] == '#') {
                ++pos;
            }
            std::string_view header = text_util::trim(l.substr(pos));
            std::string clean = text_util::to_ascii_lower(header);
            for (char& ch : clean) {
                if (ch == ' ' || ch == '-') {
                    ch = '_';
                }
            }
            current_id = std::move(clean);
            current_name = std::string(header);
        } else {
            const std::size_t colon = l.find(':');
            if (colon != std::string_view::npos) {
                std::string key = text_util::to_ascii_lower(text_util::trim(l.substr(0, colon)));
                std::string_view val = text_util::trim(l.substr(colon + 1));
                if (key == "description") {
                    current_desc = std::string(val);
                } else if (key == "skills") {
                    for (auto& item : split_comma_trimmed(val)) {
                        current_skills.push_back(std::move(item));
                    }
                } else if (key == "tools") {
                    for (auto& item : split_comma_trimmed(val)) {
                        current_tools.push_back(std::move(item));
                    }
                }
            }
        }
    }
    finalize();
    return agents;
}

} // namespace

namespace {

std::vector<std::pair<std::string, Skill>> collect_builtin_skills() {
    std::vector<std::pair<std::string, Skill>> out;
    auto add = [&](std::string id, std::string_view raw) {
        Skill s = parse_skill_markdown_impl(id, raw, SkillSource::BuiltIn);
        std::string key = s.id;
        out.emplace_back(std::move(key), std::move(s));
    };
    add("clean_code", prompts::skill_clean_code());
    add("debugging", prompts::skill_debugging());
    add("research", prompts::skill_research());
    add("verification", prompts::skill_verification());
    add("testing", prompts::skill_testing());
    add("git_workflow", prompts::skill_git_workflow());
    return out;
}

std::vector<std::pair<std::string, AgentArchetype>> collect_builtin_archetypes() {
    using namespace tool_names;
    std::vector<std::pair<std::string, AgentArchetype>> out;

    auto add = [&](std::string id,
                   std::string name,
                   std::string description,
                   std::vector<std::string> skills,
                   std::vector<std::string> tools) {
        AgentArchetype a;
        a.name = std::move(name);
        a.description = std::move(description);
        a.skills = std::move(skills);
        a.tools = std::move(tools);
        a.source = SkillSource::BuiltIn;
        out.emplace_back(std::move(id), std::move(a));
    };

    add("coder",
        "Software Engineer",
        "System architecture, modular design, clean coding, and test suites.",
        {"clean_code", "testing", "git_workflow"},
        {std::string(TOOL_READ_FILE),
         std::string(TOOL_WRITE_FILE),
         std::string(TOOL_REPLACE),
         std::string(TOOL_RUN_COMMAND),
         std::string(TOOL_GREP_SEARCH),
         std::string(TOOL_GLOB),
         std::string(TOOL_REBIRTH),
         std::string(TOOL_REPLY_TO_ARBITRATOR)});

    add("debugger",
        "Systems Debugger",
        "Crash forensics, root-cause isolation, interactive stepping, and surgical fixes.",
        {"debugging", "testing", "git_workflow"},
        {std::string(TOOL_READ_FILE),
         std::string(TOOL_REPLACE),
         std::string(TOOL_RUN_COMMAND),
         std::string(TOOL_PTY_SPAWN),
         std::string(TOOL_PTY_WRITE),
         std::string(TOOL_PTY_READ),
         std::string(TOOL_PTY_CLOSE),
         std::string(TOOL_PTY_LIST),
         std::string(TOOL_GREP_SEARCH),
         std::string(TOOL_GLOB),
         std::string(TOOL_REBIRTH),
         std::string(TOOL_REPLY_TO_ARBITRATOR)});

    add("researcher",
        "Information Researcher",
        "Documentation lookup, codebase reconnaissance, and factual synthesis.",
        {"research"},
        {std::string(TOOL_READ_FILE),
         std::string(TOOL_GREP_SEARCH),
         std::string(TOOL_GLOB),
         std::string(TOOL_RUN_COMMAND),
         std::string(TOOL_WRITE_FILE),
         std::string(TOOL_REBIRTH),
         std::string(TOOL_REPLY_TO_ARBITRATOR)});

    add("validator",
        "Quality Auditor",
        "Independent quality verification, code inspection, and formal verdict submission.",
        {"verification", "git_workflow"},
        {std::string(TOOL_READ_FILE),
         std::string(TOOL_GREP_SEARCH),
         std::string(TOOL_GLOB),
         std::string(TOOL_LEAVE_VERDICT),
         std::string(TOOL_REPLY_TO_ARBITRATOR)});

    add("generalist",
        "Supreme Polymath",
        "Dense reasoning, cross-domain logic, and holistic problem solving.",
        {"clean_code", "research", "testing", "git_workflow"},
        {std::string(TOOL_READ_FILE),
         std::string(TOOL_WRITE_FILE),
         std::string(TOOL_REPLACE),
         std::string(TOOL_RUN_COMMAND),
         std::string(TOOL_GREP_SEARCH),
         std::string(TOOL_GLOB),
         std::string(TOOL_REBIRTH),
         std::string(TOOL_REPLY_TO_ARBITRATOR)});

    add("planner",
        "Strategic Planner",
        "Mission architecture, dependency-ordered phased planning, and task decomposition.",
        {},
        {std::string(TOOL_READ_FILE),
         std::string(TOOL_GREP_SEARCH),
         std::string(TOOL_GLOB),
         std::string(TOOL_CREATE_PLAN),
         std::string(TOOL_REBIRTH),
         std::string(TOOL_REPLY_TO_ARBITRATOR)});

    return out;
}

void load_skills_dir_into(std::map<std::string, Skill>& skills_map,
                          const std::filesystem::path& dir,
                          SkillSource source) {
    std::error_code ec;
    std::vector<std::filesystem::directory_entry> entries;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        entries.push_back(entry);
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return a.path().filename() < b.path().filename(); });

    for (const auto& entry : entries) {
        const auto path = entry.path();
        if (path_is_directory(path)) {
            const auto sub_skill = path / "SKILL.md";
            if (path_is_regular_file(sub_skill)) {
                if (auto content = read_text_file(sub_skill)) {
                    const std::string id = path.filename().string();
                    Skill skill = parse_skill_markdown_impl(id, *content, source);
                    const std::string key = skill.id;
                    skills_map.insert_or_assign(key, std::move(skill));
                }
            }
        } else if (path_is_regular_file(path) && path.extension() == ".md") {
            std::string stem = path.stem().string();
            if (text_util::eq_ignore_ascii_case(stem, "README")) {
                continue;
            }
            if (auto content = read_text_file(path)) {
                Skill skill = parse_skill_markdown_impl(stem, *content, source);
                const std::string key = skill.id;
                skills_map.insert_or_assign(key, std::move(skill));
            }
        }
    }
}

void load_archetypes_file_into(std::map<std::string, AgentArchetype>& archetypes_map,
                               const std::filesystem::path& file,
                               SkillSource source) {
    if (auto content = read_text_file(file)) {
        for (auto& parsed : parse_archetypes_with_id(*content, source)) {
            archetypes_map.insert_or_assign(parsed.id, std::move(parsed.arch));
        }
    }
}

std::string truncate_utf8_bytes(std::string text, std::size_t max_bytes, std::string_view suffix) {
    if (text.size() <= max_bytes) {
        return text;
    }
    std::size_t end = max_bytes;
    while (end > 0 && !text_util::is_char_boundary(text, end)) {
        --end;
    }
    text.resize(end);
    text.append(suffix);
    return text;
}

} // namespace

Catalog Catalog::built_in_only() {
    Catalog cat;
    for (auto& [key, skill] : collect_builtin_skills()) {
        cat.skills_.insert_or_assign(key, std::move(skill));
    }
    for (auto& [key, arch] : collect_builtin_archetypes()) {
        cat.archetypes_.insert_or_assign(key, std::move(arch));
    }
    return cat;
}

Catalog Catalog::discover(const std::filesystem::path& workspace_root) {
    Catalog cat = built_in_only();

    // 1. User level (~/.marmel/skills/ and ~/.marmel/ARCHETYPES.md)
    if (auto home = config::home_dir()) {
        const auto user_marmel = *home / ".marmel";
        const auto user_skills_dir = user_marmel / "skills";
        if (path_is_directory(user_skills_dir)) {
            load_skills_dir_into(cat.skills_, user_skills_dir, SkillSource::Global);
        }
        const auto user_agents_file = user_marmel / std::string(ARCHETYPES_FILE);
        if (path_is_regular_file(user_agents_file)) {
            load_archetypes_file_into(cat.archetypes_, user_agents_file, SkillSource::Global);
        }
    }

    // 2. Project level (<workspace>/skills/ and <workspace>/ARCHETYPES.md)
    const auto project_skills_dir = workspace_root / "skills";
    if (path_is_directory(project_skills_dir)) {
        load_skills_dir_into(cat.skills_, project_skills_dir, SkillSource::Workspace);
    }
    const auto project_agents_file = workspace_root / std::string(ARCHETYPES_FILE);
    if (path_is_regular_file(project_agents_file)) {
        load_archetypes_file_into(cat.archetypes_, project_agents_file, SkillSource::Workspace);
    }

    return cat;
}

const Skill* Catalog::find_skill(std::string_view id) const {
    auto it = skills_.find(std::string(id));
    if (it == skills_.end()) {
        return nullptr;
    }
    return &it->second;
}

const AgentArchetype* Catalog::find_archetype(std::string_view name) const {
    auto it = archetypes_.find(std::string(name));
    if (it == archetypes_.end()) {
        return nullptr;
    }
    return &it->second;
}

std::string Catalog::render_catalog_summary() const {
    std::ostringstream out;
    out << "## Available Skills in Catalog\n";
    // std::map is already ordered by key (id) ascending.
    for (const auto& [id, skill] : skills_) {
        out << "- **`" << id << "`** (" << skill.name << "): "
            << (skill.description.empty() ? std::string("Domain guidance") : skill.description) << "\n";
        out << "  Suggested Tools: ";
        if (skill.tools.empty()) {
            out << "None";
        } else {
            for (std::size_t i = 0; i < skill.tools.size(); ++i) {
                if (i > 0) out << ", ";
                out << skill.tools[i];
            }
        }
        out << "\n";
    }

    out << "\n## Available Tools in Environment\n";
    for (const auto& tool : types::ToolDef::default_tools()) {
        out << "- `" << tool.function.name << "`: " << tool.function.description << "\n";
    }
    return out.str();
}

std::string load_project_instructions(const std::filesystem::path& workspace_root) {
    std::vector<std::filesystem::path> sources;

    if (auto home = config::home_dir()) {
        if (auto user = instruction_file_in(*home / ".marmel")) {
            sources.push_back(*user);
        }
    }
    if (auto project = instruction_file_in(workspace_root)) {
        if (std::find(sources.begin(), sources.end(), *project) == sources.end()) {
            sources.push_back(*project);
        }
    }

    std::string body;
    for (const auto& path : sources) {
        auto raw = read_text_file(path);
        if (!raw.has_value()) {
            continue;
        }
        const std::string normalized = replace_crlf(*raw);
        const std::string_view text = text_util::trim(normalized);
        if (text.empty()) {
            continue;
        }
        if (!body.empty()) {
            body.append("\n\n");
        }
        body.append(text);
    }

    if (body.empty()) {
        return {};
    }

    body = truncate_utf8_bytes(std::move(body), MAX_INSTRUCTIONS_BYTES,
                               "\n[... AGENTS.md truncated ...]");

    std::string out;
    out.reserve(body.size() + 100);
    out.append("\n\n# Project Instructions (AGENTS.md)\n"
               "These rules are mandatory for all work in this repository.\n\n");
    out.append(body);
    out.push_back('\n');
    return out;
}

std::string nested_instructions_for(const std::filesystem::path& workspace_root,
                                    const std::filesystem::path& target_dir) {
    std::error_code ec;
    std::filesystem::path root = std::filesystem::weakly_canonical(workspace_root, ec);
    if (ec) {
        root = workspace_root.lexically_normal();
    }

    std::filesystem::path target = target_dir;
    if (!target.is_absolute()) {
        target = root / target;
    }
    // If target is an existing directory, walk down to it inclusive; otherwise treat
    // it as a file path and inspect its parent directory.
    std::filesystem::path base_dir = target;
    if (!path_is_directory(base_dir)) {
        base_dir = target.parent_path();
    }
    if (base_dir.empty()) {
        return {};
    }

    std::filesystem::path canonical_base = std::filesystem::weakly_canonical(base_dir, ec);
    if (ec) {
        canonical_base = base_dir.lexically_normal();
    }

    // Compute lexical relative path from root to base_dir.
    auto root_it = root.begin();
    auto base_it = canonical_base.begin();
    while (root_it != root.end() && base_it != canonical_base.end() && *root_it == *base_it) {
        ++root_it;
        ++base_it;
    }
    if (root_it != root.end()) {
        // target_dir is outside workspace_root.
        return {};
    }
    if (base_it == canonical_base.end()) {
        // base_dir equals workspace_root; no nested directories.
        return {};
    }

    namespace fs = std::filesystem;
    fs::path current = root;
    std::vector<std::string> parts;
    for (; base_it != canonical_base.end(); ++base_it) {
        if (base_it->empty() || *base_it == ".") {
            continue;
        }
        current /= *base_it;
        auto instr = instruction_file_in(current);
        if (!instr.has_value()) {
            continue;
        }
        auto content = read_text_file(*instr);
        if (!content.has_value()) {
            continue;
        }
        std::string normalized = replace_crlf(*content);
        std::string_view trimmed = text_util::trim(normalized);
        if (trimmed.empty()) {
            continue;
        }
        const std::string shown = *instr == root ? instr->filename().string()
                                                 : std::filesystem::relative(*instr, root, ec).generic_string();
        std::string part;
        part.reserve(shown.size() + trimmed.size() + 4);
        part.append("## ");
        part.append(ec ? instr->string() : shown);
        part.push_back('\n');
        part.append(trimmed);
        parts.push_back(std::move(part));
    }

    if (parts.empty()) {
        return {};
    }

    std::string body;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) body.append("\n\n");
        body.append(parts[i]);
    }

    body = truncate_utf8_bytes(std::move(body), MAX_NESTED_INSTRUCTIONS_BYTES,
                               "\n[... nested instructions truncated ...]");

    std::string out;
    out.reserve(body.size() + 120);
    out.append("\n\n[Directory-specific instructions that apply to this file; "
               "they take precedence over the project-level rules]\n");
    out.append(body);
    return out;
}

} // namespace marmel::agents

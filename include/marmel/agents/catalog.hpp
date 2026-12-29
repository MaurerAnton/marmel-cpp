// SPDX-License-Identifier: AGPL-3.0-only
// Dynamic Skill & Archetype Catalog: built-in skills, custom skills/ YAML
// frontmatter discovery, ARCHETYPES.md parsing, and nested AGENTS.md /
// CLAUDE.md / GEMINI.md project instructions.
// Rust origin: src/agents/catalog.rs.
#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace marmel::agents {

enum class SkillSource {
    BuiltIn,
    Global,
    Workspace,
};

struct Skill {
    std::string id;
    std::string name;
    std::string description;
    std::vector<std::string> tools;
    std::string body;
    SkillSource source = SkillSource::BuiltIn;
};

struct AgentArchetype {
    std::string name;
    std::string description;
    std::vector<std::string> skills;
    std::vector<std::string> tools;
    SkillSource source = SkillSource::BuiltIn;
};

class Catalog {
public:
    static Catalog discover(const std::filesystem::path& workspace_root);
    static Catalog built_in_only();

    const std::map<std::string, Skill>& skills() const noexcept { return skills_; }
    const std::map<std::string, AgentArchetype>& archetypes() const noexcept { return archetypes_; }

    const Skill* find_skill(std::string_view id) const;
    const AgentArchetype* find_archetype(std::string_view name) const;
    std::string render_catalog_summary() const;

private:
    std::map<std::string, Skill> skills_;
    std::map<std::string, AgentArchetype> archetypes_;
};

/// Discover project instructions (AGENTS.md -> CLAUDE.md -> GEMINI.md fallback)
/// from ~/.marmel/ and workspace root.
std::string load_project_instructions(const std::filesystem::path& workspace_root);

/// Discover nested AGENTS.md/CLAUDE.md/GEMINI.md files along ancestor path from
/// workspace root down to `target_dir`.
std::string nested_instructions_for(const std::filesystem::path& workspace_root,
                                    const std::filesystem::path& target_dir);

} // namespace marmel::agents

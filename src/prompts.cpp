// SPDX-License-Identifier: AGPL-3.0-only
// Embedded prompt accessors, workspace environment block, and MCP server
// guidance formatter.
// Rust origin: src/prompts.rs.

#include "marmel/prompts.hpp"

#include <cstdlib>
#include <filesystem>
#include <set>
#include <sstream>

#include "marmel/generated/embedded_prompts.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/text_util.hpp"

namespace marmel::prompts {

namespace {

std::string compose_role_prompt(std::string_view base) {
    std::string out;
    out.reserve(base.size() + 2 + embedded::PROMPT_TOOL_REASONING_MD.size());
    out.append(base);
    out.append("\n\n");
    out.append(embedded::PROMPT_TOOL_REASONING_MD);
    return out;
}

std::string_view platform_os_name() noexcept {
#if defined(__linux__)
    return "linux";
#elif defined(__APPLE__)
    return "macos";
#elif defined(_WIN32)
    return "windows";
#elif defined(__FreeBSD__)
    return "freebsd";
#else
    return "unix";
#endif
}

std::string_view platform_arch_name() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "aarch64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#elif defined(__arm__)
    return "arm";
#elif defined(__riscv)
    return "riscv64";
#else
    return "unknown";
#endif
}

} // namespace

std::string_view tool_reasoning_guidance() {
    return embedded::PROMPT_TOOL_REASONING_MD;
}

const std::string& system_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_SYSTEM_MD);
    return v;
}
const std::string& steer_arbitrator_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_STEER_ARBITRATOR_MD);
    return v;
}
const std::string& coder_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_CODER_MD);
    return v;
}
const std::string& debugger_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_DEBUGGER_MD);
    return v;
}
const std::string& researcher_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_RESEARCHER_MD);
    return v;
}
const std::string& generalist_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_GENERALIST_MD);
    return v;
}
const std::string& validator_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_VALIDATOR_MD);
    return v;
}
const std::string& validator_coder_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_VALIDATOR_CODER_MD);
    return v;
}
const std::string& validator_debugger_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_VALIDATOR_DEBUGGER_MD);
    return v;
}
const std::string& validator_researcher_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_VALIDATOR_RESEARCHER_MD);
    return v;
}
const std::string& validator_generalist_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_VALIDATOR_GENERALIST_MD);
    return v;
}
const std::string& validator_planner_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_VALIDATOR_PLANNER_MD);
    return v;
}
const std::string& planner_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_PLANNER_MD);
    return v;
}
const std::string& prompt_builder_prompt() {
    static const std::string v = compose_role_prompt(embedded::PROMPT_PROMPT_BUILDER_MD);
    return v;
}

std::string_view skill_clean_code() { return embedded::PROMPT_SKILLS_CLEAN_CODE_MD; }
std::string_view skill_debugging() { return embedded::PROMPT_SKILLS_DEBUGGING_MD; }
std::string_view skill_research() { return embedded::PROMPT_SKILLS_RESEARCH_MD; }
std::string_view skill_verification() { return embedded::PROMPT_SKILLS_VERIFICATION_MD; }
std::string_view skill_testing() { return embedded::PROMPT_SKILLS_TESTING_MD; }
std::string_view skill_git_workflow() { return embedded::PROMPT_SKILLS_GIT_WORKFLOW_MD; }

std::string format_environment_block() {
    std::string_view os = platform_os_name();
    std::string_view arch = platform_arch_name();
    const char* shell_env = std::getenv("SHELL");
    std::string shell;
    if (shell_env && *shell_env != '\0') {
        shell = shell_env;
    } else {
#ifdef _WIN32
        shell = "powershell/cmd";
#else
        shell = "bash/sh";
#endif
    }
    std::error_code ec;
    auto cwd_path = std::filesystem::current_path(ec);
    std::string cwd = ec ? "." : cwd_path.string();

    std::ostringstream oss;
    oss << "## Workspace & Environment\n"
        << "- Operating System: `" << os << "` (" << arch << ")\n"
        << "- Shell: `" << shell << "`\n"
        << "- Current Working Directory (CWD): `" << cwd << "`\n"
        << "- All relative file paths, workspace tool executions, commands, and search operations resolve against this workspace directory.";
    return oss.str();
}

std::string format_mcp_prompt_block(const config::Config& cfg,
                                    const std::vector<std::string>& mcp_servers) {
    if (mcp_servers.empty()) {
        return {};
    }

    std::vector<std::string> sections;
    std::set<std::string> seen;

    for (const auto& server_name : mcp_servers) {
        if (!seen.insert(server_name).second) {
            continue;
        }
        auto server_tools = harness::allowed_mcp_tools({server_name});
        auto raw_inst = harness::mcp_server_instructions(server_name);
        std::optional<std::string> server_instructions;
        if (raw_inst.has_value()) {
            auto t = text_util::trim(*raw_inst);
            if (!t.empty()) server_instructions = std::string(t);
        }

        std::optional<std::string> custom_prompt;
        if (auto it = cfg.mcp_servers.find(server_name); it != cfg.mcp_servers.end() && it->second.prompt.has_value()) {
            auto t = text_util::trim(*it->second.prompt);
            if (!t.empty()) custom_prompt = std::string(t);
        }

        if (server_tools.empty() && !server_instructions.has_value() && !custom_prompt.has_value()) {
            continue;
        }

        std::ostringstream block;
        block << "### MCP Server: `" << server_name << "`\n";
        if (!server_tools.empty()) {
            block << "- Available MCP tools (invoke with `" << server_name << "__<tool>` prefix): ";
            for (std::size_t i = 0; i < server_tools.size(); ++i) {
                if (i > 0) block << ", ";
                block << "`" << server_tools[i].qualified_name() << "`";
            }
            block << "\n";
        }
        if (server_instructions.has_value()) {
            block << "- Server instructions: " << *server_instructions << "\n";
        }
        if (custom_prompt.has_value() &&
            (!server_instructions.has_value() || *server_instructions != *custom_prompt)) {
            block << *custom_prompt;
            if (custom_prompt->empty() || custom_prompt->back() != '\n') {
                block << "\n";
            }
        }
        sections.push_back(block.str());
    }

    if (sections.empty()) {
        return {};
    }

    std::ostringstream out;
    out << "\n## MCP Server Guidance\n"
        << "When a configured MCP server below provides domain tools or instructions relevant to a task "
        << "(such as local reference archives, documentation indexes, or specialized search):\n"
        << "- **Planning (`planner` / `create_plan`):** When formulating `# Execution Plan` (`.marmel/execution_plan.md`), "
        << "explicitly shape discovery, research, and implementation tasks around the configured MCP servers and their instructions below — "
        << "write task lines (`- [ ] [t-xxx] ...`) that direct the assigned specialist to query the relevant MCP tools first before external web lookups.\n"
        << "- **Delegation (`delegate_task`):** Include the relevant MCP tools and usage workflow in every delegated task brief.\n"
        << "- **Specialist Execution (`researcher`, `coder`, `debugger`, `generalist`, `validator`):** "
        << "**Prefer using these MCP tools first** before falling back to generic shell commands (`curl`) or external web lookups.\n\n";
    for (std::size_t i = 0; i < sections.size(); ++i) {
        if (i > 0) out << "\n";
        out << sections[i];
    }
    return out.str();
}

} // namespace marmel::prompts

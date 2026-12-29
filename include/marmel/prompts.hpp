// SPDX-License-Identifier: AGPL-3.0-only
// Statically embedded prompts (generated at build time from prompts/**/*.md)
// plus workspace environment and MCP Server Guidance prompt builders.
// Rust origin: src/prompts.rs.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "marmel/config.hpp"

namespace marmel::prompts {

std::string_view tool_reasoning_guidance();

const std::string& system_prompt();
const std::string& steer_arbitrator_prompt();
const std::string& coder_prompt();
const std::string& debugger_prompt();
const std::string& researcher_prompt();
const std::string& generalist_prompt();
const std::string& validator_prompt();
const std::string& validator_coder_prompt();
const std::string& validator_debugger_prompt();
const std::string& validator_researcher_prompt();
const std::string& validator_generalist_prompt();
const std::string& validator_planner_prompt();
const std::string& planner_prompt();
const std::string& prompt_builder_prompt();

std::string_view skill_clean_code();
std::string_view skill_debugging();
std::string_view skill_research();
std::string_view skill_verification();
std::string_view skill_testing();
std::string_view skill_git_workflow();

std::string format_environment_block();

/// Format markdown `## MCP Server Guidance` for allowed MCP servers.
/// Queries live MCP gate for tools & handshake instructions plus config prompts.
std::string format_mcp_prompt_block(const config::Config& cfg,
                                    const std::vector<std::string>& mcp_servers);

} // namespace marmel::prompts

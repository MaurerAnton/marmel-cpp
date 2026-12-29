// SPDX-License-Identifier: AGPL-3.0-only
// JIT Agent Architect (PromptBuilder): synthesizes tailored task blueprints,
// validation briefs, tool allowlists, and .marmel/prompts/<task_id>.md files.
// Rust origin: src/agents/prompt_builder.rs.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/agents/catalog.hpp"
#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/plan_parse.hpp"

namespace marmel::agents {

class PromptBuilder {
public:
    /// Synthesize a tailored blueprint deterministically offline (used on plan creation
    /// and fallback when no LLM PromptBuilder call is needed).
    static AgentBlueprint build_offline_blueprint(Agent base_agent,
                                                  std::string_view task_brief,
                                                  std::optional<std::string_view> task_id,
                                                  plan_parse::ValidationDirective directive,
                                                  const Catalog& catalog,
                                                  const config::Config& cfg);

    /// Synthesize a blueprint via LLM PromptArchitect call (with offline fallback).
    static AgentBlueprint build_blueprint_llm(Agent base_agent,
                                              std::string_view task_brief,
                                              std::optional<std::string_view> task_id,
                                              plan_parse::ValidationDirective directive,
                                              const Catalog& catalog,
                                              const config::Config& cfg,
                                              const async::CancelToken* cancel = nullptr,
                                              const std::vector<std::string>& context_snippets = {});

    /// Pre-generate `.marmel/prompts/<task_id>.md`, `<task_id>-validation.md`,
    /// or `<task_id>-validation-skip.md` for every task in `plan_markdown`.
    static void pregenerate_for_plan_offline(std::string_view plan_markdown,
                                             const Catalog& catalog,
                                             const std::filesystem::path& prompts_dir);

    /// Load an already-synthesized blueprint from `.marmel/prompts/<task_id>.md` if valid.
    static std::optional<AgentBlueprint> load_saved_blueprint(
        const std::filesystem::path& prompts_dir,
        std::string_view task_id);

    /// Save a blueprint (and optional validation brief or skip record) to `prompts_dir`.
    static bool save_blueprint(const std::filesystem::path& prompts_dir,
                               std::string_view task_id,
                               const AgentBlueprint& bp,
                               std::string* err_out = nullptr);

    /// Record an ad-hoc validation skip for `task_id` (removes any stale `-validation.md`
    /// brief first, then writes `<task_id>-validation-skip.md`).
    static bool record_adhoc_no_validation(
        const std::filesystem::path& prompts_dir,
        std::string_view task_id,
        std::string_view reason = "Plan directive (no-validate): validation not required",
        std::string* err_out = nullptr);
};

} // namespace marmel::agents

// SPDX-License-Identifier: AGPL-3.0-only
// Execution-plan tool handlers (create_plan, archive_current_plan,
// pause_execution, pause_subagent, resume_subagent).
// Rust origin: src/harness/plan.rs.

#include "marmel/harness/plan.hpp"

#include <exception>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include "marmel/agents/catalog.hpp"
#include "marmel/agents/prompt_builder.hpp"
#include "marmel/agents/roles.hpp"
#include "marmel/agents/validation.hpp"
#include "marmel/config.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/plan_parse.hpp"
#include "marmel/session/session.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"

namespace marmel::harness::plan {

namespace {

std::string join_csv(const std::vector<std::string>& items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.append(", ");
        out.append(items[i]);
    }
    return out;
}

bool has_execution_plan_heading(std::string_view md) {
    std::size_t pos = 0;
    while (pos <= md.size()) {
        std::size_t nl = md.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
                                    ? md.substr(pos)
                                    : md.substr(pos, nl - pos);
        if (text_util::eq_ignore_ascii_case(text_util::trim(line), "# Execution Plan")) {
            return true;
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return false;
}

config::Config active_or_loaded_config() {
    if (auto active = config::get_active(); active.has_value()) {
        return *active;
    }
    try {
        return config::load(std::nullopt);
    } catch (...) {
        return config::Config{};
    }
}

} // namespace

DispatchOutcome write_plan(std::string_view md,
                           const std::optional<manager::Plan>& custom_plan) {
    const config::Config cfg = active_or_loaded_config();
    const async::CancelToken token = custom_plan.has_value()
                                         ? async::CancelToken()
                                         : orchestrator::global_cancellation_token();

    std::optional<bool> planner_val;
    if (auto it = cfg.orchestration.specialists.find("planner");
        it != cfg.orchestration.specialists.end()) {
        planner_val = it->second.enable_validator;
    }
    std::optional<bool> validator_val;
    if (auto it = cfg.orchestration.specialists.find(
            std::string(agents::agent_as_str(agents::Agent::Validator)));
        it != cfg.orchestration.specialists.end()) {
        validator_val = it->second.enable_validator;
    }
    const bool auto_validate_enabled = planner_val.value_or(validator_val.value_or(true));

    if (auto_validate_enabled) {
        if (!has_execution_plan_heading(md)) {
            const std::string critique =
                "Missing required `# Execution Plan` top-level heading. Start the plan with `# Execution Plan`.";
            async::log_warn("harness::plan",
                            "create_plan rejected by deterministic pre-check: " + critique);
            return {ToolResult::err(
                        "Execution plan rejected by Strategic Plan Auditor:\n" + critique +
                        "\n\nPlease revise the execution plan addressing the auditor's critique "
                        "and call create_plan again."),
                    std::nullopt};
        }
        if (plan_parse::all_task_ids(md).empty()) {
            const std::string critique =
                "Plan contains no recognizable task items (`- [ ] [t-xxx] Description (role)`).";
            async::log_warn("harness::plan",
                            "create_plan rejected by deterministic pre-check: " + critique);
            return {ToolResult::err(
                        "Execution plan rejected by Strategic Plan Auditor:\n" + critique +
                        "\n\nPlease revise the execution plan addressing the auditor's critique "
                        "and call create_plan again."),
                    std::nullopt};
        }

        try {
            auto audit = agents::validation::run_plan_validation(md, cfg, token);
            if (audit.kind == agents::validation::PlanAuditOutcomeKind::Approved) {
                async::log_info("harness::plan",
                                "create_plan approved by Strategic Plan Auditor: " + audit.text);
            } else if (audit.kind == agents::validation::PlanAuditOutcomeKind::Rejected) {
                async::log_warn("harness::plan",
                                "create_plan rejected by Strategic Plan Auditor: " + audit.text);
                if (token.is_cancelled()) {
                    return {ToolResult::err("Execution plan rejected by Strategic Plan Auditor:\n" +
                                            audit.text),
                            std::nullopt};
                }
                return {ToolResult::err(
                            "Execution plan rejected by Strategic Plan Auditor:\n" + audit.text +
                            "\n\nPlease revise the execution plan addressing the auditor's "
                            "critique and call create_plan again."),
                        std::nullopt};
            } else {
                async::log_warn("harness::plan",
                                "create_plan plan audit ended without a verdict: " + audit.text);
                return {ToolResult::err(
                            "Execution plan audit did not complete: the Strategic Plan Auditor "
                            "pass ended without recording a verdict (" +
                            audit.text +
                            ").\n\nThis is not a judgement on the plan content — the plan was "
                            "never judged, and it has NOT been written. Please call create_plan "
                            "again with the same plan. If the audit keeps exhausting its budget, "
                            "split the plan into smaller phases with fewer, more atomic tasks so "
                            "the auditor can finish within its bounds."),
                        std::nullopt};
            }
        } catch (const std::exception& ex) {
            const std::string msg = ex.what();
            if (token.is_cancelled() || msg.find("aborted by cancellation") != std::string::npos) {
                async::log_warn("harness::plan",
                                "create_plan aborted during plan validation: " + msg);
                return {ToolResult::err("Execution plan rejected by Strategic Plan Auditor:\n" +
                                        msg),
                        std::nullopt};
            }
            async::log_warn("harness::plan", "Plan validation skipped due to error: " + msg);
        }
    }

    const manager::Plan plan = custom_plan.value_or(manager::Plan{});
    std::string create_err;
    if (!plan.create(md, &create_err)) {
        return {std::nullopt, ToolError::execution(create_err)};
    }

    const std::filesystem::path prompts_dir = plan.dir() / "prompts";
    const std::filesystem::path ws_root =
        plan.dir().has_parent_path() ? plan.dir().parent_path() : plan.dir();
    const agents::Catalog catalog = agents::Catalog::discover(ws_root);
    agents::PromptBuilder::pregenerate_for_plan_offline(md, catalog, prompts_dir);

    const std::vector<std::string> pending = plan.pending_tasks();
    const std::string pending_str = pending.empty() ? "none" : join_csv(pending);

    const auto par_cap = config::effective_parallel_capacity(cfg);
    std::string dispatch_hint;
    if (par_cap.has_value() && *par_cap == 1) {
        dispatch_hint =
            "Phase is now EXECUTING. Because `max_sessions = 1` on the active backend, you MUST "
            "schedule tasks sequentially: emit ONLY ONE `delegate_task` tool call per turn "
            "(starting with the first pending task) and wait for it to finish before delegating "
            "the next task. Do NOT call create_plan again unless you explicitly intend to "
            "overwrite the plan.";
    } else if (par_cap.has_value()) {
        dispatch_hint =
            "Phase is now EXECUTING. The system is configured for up to " +
            std::to_string(*par_cap) +
            " concurrent worker sessions in parallel. When pending tasks are independent, emit up "
            "to " +
            std::to_string(*par_cap) +
            " `delegate_task` tool calls in parallel this turn to maximize throughput. Do NOT call "
            "create_plan again unless you explicitly intend to overwrite the plan.";
    } else {
        dispatch_hint =
            "Phase is now EXECUTING. You must proceed immediately to emit `delegate_task` tool "
            "calls for the first pending task(s). Do NOT call create_plan again unless you "
            "explicitly intend to overwrite the plan.";
    }

    return {ToolResult::ok("Execution plan written to .marmel/execution_plan.md.\n"
                           "Recognized pending tasks: [" +
                           pending_str + "].\n" + dispatch_hint),
            std::nullopt};
}

DispatchOutcome archive_plan() {
    if (orchestrator::has_active_workers()) {
        return {ToolResult::err("Cannot archive plan while background specialist workers are still "
                                "actively running."),
                std::nullopt};
    }
    const manager::Plan plan;
    std::string err;
    auto dest = plan.archive(&err);
    if (!err.empty()) {
        return {std::nullopt, ToolError::execution(err)};
    }
    if (dest.has_value()) {
        return {ToolResult::ok("plan archived to " + dest->string()), std::nullopt};
    }
    std::error_code ec;
    if (std::filesystem::exists(plan.plan_path(), ec)) {
        const auto pending = plan.pending_tasks();
        if (pending.empty()) {
            return {ToolResult::err("plan is not complete and cannot be archived yet: no task is "
                                    "checked off `[x]`, so nothing in this plan has been completed"),
                    std::nullopt};
        }
        return {ToolResult::err("plan is not complete and cannot be archived yet — " +
                                std::to_string(pending.size()) +
                                " task(s) still pending: " + join_csv(pending)),
                std::nullopt};
    }
    return {ToolResult::ok("no plan file to archive"), std::nullopt};
}

DispatchOutcome handle_pause_execution(const Json& /*args*/) {
    return {std::nullopt,
            ToolError::forbidden(std::string(tool_names::TOOL_PAUSE_EXECUTION),
                                 "model (execution control belongs to the user)")};
}

DispatchOutcome control_subagent(const Json& args, bool paused) {
    const std::string_view tool =
        paused ? tool_names::TOOL_PAUSE_SUBAGENT : tool_names::TOOL_RESUME_SUBAGENT;
    std::string key;
    if (const Json* k = args.get("worker_key"); k && k->is_string()) {
        key = k->as_string();
    }
    if (text_util::trim(key).empty()) {
        return {std::nullopt,
                ToolError::bad_arguments(std::string(tool),
                                         "worker_key must name exactly one live subagent registry key")};
    }

    if (auto err = orchestrator::worker_pause::set_paused(key, paused); !err.has_value()) {
        if (paused) {
            return {ToolResult::ok("Pause requested for " + key +
                                   "; current tools may finish first. Task and context are "
                                   "preserved. Call resume_subagent to continue it."),
                    std::nullopt};
        }
        return {ToolResult::ok("Resume requested for " + key + "; the same task continues."),
                std::nullopt};
    } else {
        if (paused && session::retire_interrupted_worker(key).has_value()) {
            return {ToolResult::ok("Subagent '" + key +
                                   "' was not actively running (interrupted or already finished). "
                                   "It has been retired and cleared from the active registry."),
                    std::nullopt};
        }
        return {ToolResult::err(*err), std::nullopt};
    }
}

} // namespace marmel::harness::plan

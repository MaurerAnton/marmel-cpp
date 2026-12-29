// SPDX-License-Identifier: AGPL-3.0-only
// Automated validator loop, Strategic Plan Auditor, validation-brief probing,
// and leave_verdict parsing.
// Rust origin: src/agents/validation.rs.

#include "marmel/agents/validation.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "marmel/agents/catalog.hpp"
#include "marmel/agents/roles.hpp"
#include "marmel/agents/runner.hpp"
#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/debug_log.hpp"
#include "marmel/harness/common.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/harness/monitor.hpp"
#include "marmel/json.hpp"
#include "marmel/llm/client.hpp"
#include "marmel/llm/stream.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/markers.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/pool.hpp"
#include "marmel/orchestrator/registry.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/prompts.hpp"
#include "marmel/session/session.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"
#include "marmel/types.hpp"

namespace marmel::agents::validation {

namespace {

inline constexpr std::string_view NO_EXPLICIT_APPROVAL_REASON =
    "No explicit verdict recorded: the verdict file does not record an explicit approval, "
    "so the deliverable is treated as not approved.";

const std::string& validator_role_prompt_for(Agent agent) {
    switch (agent) {
        case Agent::Coder: return prompts::validator_coder_prompt();
        case Agent::Debugger: return prompts::validator_debugger_prompt();
        case Agent::Researcher: return prompts::validator_researcher_prompt();
        case Agent::Generalist: return prompts::validator_generalist_prompt();
        default: return prompts::validator_prompt();
    }
}

std::optional<std::string> normalized_reasoning_effort(const std::optional<std::string>& raw) {
    if (!raw.has_value()) {
        return std::nullopt;
    }
    std::string_view trimmed = text_util::trim(*raw);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    return std::string(trimmed);
}

std::string_view trim_verdict_word(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == '\'' || s.front() == '"' ||
                          s.front() == '`' || s.front() == '.')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == '\'' || s.back() == '"' ||
                          s.back() == '`' || s.back() == '.')) {
        s.remove_suffix(1);
    }
    return s;
}

std::optional<std::string_view> get_first_string_field(
    const Json& args,
    std::initializer_list<std::string_view> keys) {
    if (!args.is_object()) {
        return std::nullopt;
    }
    for (auto key : keys) {
        const Json* val = args.get(std::string(key));
        if (val != nullptr && val->is_string()) {
            return val->as_str_opt();
        }
    }
    return std::nullopt;
}

std::optional<bool> get_first_bool_field(
    const Json& args,
    std::initializer_list<std::string_view> keys) {
    if (!args.is_object()) {
        return std::nullopt;
    }
    for (auto key : keys) {
        const Json* val = args.get(std::string(key));
        if (val != nullptr && val->is_bool()) {
            return val->as_bool_opt();
        }
    }
    return std::nullopt;
}

std::optional<std::string> read_file_optional(const std::filesystem::path& path,
                                              std::string* err_out = nullptr) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        if (err_out) {
            *err_out = "could not open " + path.string();
        }
        return std::nullopt;
    }
    std::ostringstream oss;
    oss << in.rdbuf();
    if (in.bad()) {
        if (err_out) {
            *err_out = "read error on " + path.string();
        }
        return std::nullopt;
    }
    return oss.str();
}

std::optional<std::string> skip_record_for_task(const std::optional<std::string>& task_id) {
    if (!task_id.has_value()) {
        return std::nullopt;
    }
    const auto prompts_dir = validation_prompts_dir();
    const std::string_view norm = task_id::normalize_task_id_ref(*task_id);
    auto valid = task_id::validate_task_id(norm);
    if (!valid.is_ok()) {
        return std::nullopt;
    }
    const auto path = prompts_dir / (std::string(*valid.ok) + "-validation-skip.md");
    auto content = read_file_optional(path);
    if (!content.has_value()) {
        return std::nullopt;
    }
    const std::string_view trimmed = text_util::trim(*content);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    return std::string(trimmed);
}

struct VerdictLoopOutcome {
    bool verdict_recorded = false;
    bool approved = false;
    std::string comment;
    bool aborted = false;
    bool exhausted = false;
    std::string exhaust_reason;
};

VerdictLoopOutcome decode_fix_loop_result(const runner::FixLoopResult& res) {
    VerdictLoopOutcome out;
    out.aborted = res.aborted;
    if (res.aborted) {
        return out;
    }
    if (res.verdict_recorded && res.verdict_payload.has_value()) {
        auto parsed = Json::try_parse(*res.verdict_payload);
        if (parsed.has_value() && parsed->is_object()) {
            bool approved = false;
            if (const Json* ap = parsed->get("approved"); ap && ap->is_bool()) {
                approved = *ap->as_bool_opt();
            }
            std::string comment;
            if (const Json* txt = parsed->get("text"); txt && txt->is_string()) {
                comment = txt->as_string();
            }
            out.verdict_recorded = true;
            out.approved = approved;
            out.comment = std::move(comment);
            return out;
        }
    }
    out.exhausted = true;
    out.exhaust_reason = res.final_text.empty()
                             ? std::string("fix-loop exhausted its bounds without recording a verdict")
                             : res.final_text;
    return out;
}

const config::SpecialistConfig* find_specialist_cfg(const config::Config& cfg, std::string_view role) {
    auto it = cfg.orchestration.specialists.find(std::string(role));
    if (it == cfg.orchestration.specialists.end()) {
        return nullptr;
    }
    return &it->second;
}

llm::StreamConfig build_validator_stream_config(const config::Config& cfg,
                                                std::string_view model,
                                                const std::optional<std::string>& reasoning_effort) {
    const config::MonitoringConfig mon_cfg =
        cfg.monitoring.value_or(config::MonitoringConfig{});
    llm::StreamConfig scfg;
    scfg.model = std::string(model);
    scfg.temperature = 0.0f;
    scfg.top_p = cfg.top_p;
    scfg.frequency_penalty = cfg.frequency_penalty;
    scfg.presence_penalty = cfg.presence_penalty;
    scfg.preserve_thinking = cfg.preserve_thinking;
    scfg.recovery = false;
    scfg.repetition_threshold = mon_cfg.repetition_threshold;
    scfg.min_pattern_len = mon_cfg.min_pattern_len;
    scfg.max_stream_tokens = mon_cfg.max_stream_tokens;
    scfg.max_thinking_tokens = mon_cfg.max_thinking_tokens;
    scfg.reasoning_effort = reasoning_effort;
    return scfg;
}

} // namespace

bool is_leave_verdict_tool(std::string_view name) {
    return tool_names::is_leave_verdict_tool_name(name);
}

std::optional<ValidationOutcome> parse_leave_verdict_args(const Json& args) {
    std::optional<bool> approved_opt;

    if (auto v_str = get_first_string_field(
            args, {"verdict", "status", "decision", "result", "assessment"});
        v_str.has_value()) {
        const std::string_view s = trim_verdict_word(text_util::trim(*v_str));
        if (text_util::eq_ignore_ascii_case(s, "APPROVED") ||
            text_util::eq_ignore_ascii_case(s, "APPROVE") ||
            text_util::eq_ignore_ascii_case(s, "PASS") ||
            text_util::eq_ignore_ascii_case(s, "PASSED") ||
            text_util::eq_ignore_ascii_case(s, "ACCEPTED") ||
            text_util::eq_ignore_ascii_case(s, "ACCEPT") ||
            text_util::eq_ignore_ascii_case(s, "SUCCESS") ||
            text_util::eq_ignore_ascii_case(s, "OK")) {
            approved_opt = true;
        } else if (markers::is_failure_verdict_word(s)) {
            approved_opt = false;
        }
    } else {
        approved_opt = get_first_bool_field(args, {"verdict", "approved", "is_approved"});
    }

    std::string comments;
    if (auto c_str = get_first_string_field(
            args,
            {"comments", "comment", "feedback", "reason", "critique",
             "details", "explanation", "message", "summary"});
        c_str.has_value()) {
        comments = std::string(text_util::trim(*c_str));
    }

    const std::string upper = text_util::to_ascii_upper(comments);
    const bool has_fail_cue = markers::has_failure_verdict_cue(upper);
    const bool has_pass_cue = upper.find("APPROV") != std::string::npos ||
                              upper.find("PASS") != std::string::npos ||
                              upper.find("LGTM") != std::string::npos;
    const bool explicit_verdict_wording = has_fail_cue || has_pass_cue;

    bool approved = false;
    if (approved_opt.has_value()) {
        approved = *approved_opt;
    } else if (has_fail_cue) {
        approved = false;
    } else if (has_pass_cue) {
        approved = true;
    } else {
        approved = false;
    }

    std::string critique;
    if (!approved_opt.has_value() && !explicit_verdict_wording) {
        if (comments.empty()) {
            critique = std::string(NO_EXPLICIT_APPROVAL_REASON);
        } else {
            critique = comments + "\n\n" + std::string(NO_EXPLICIT_APPROVAL_REASON);
        }
    } else if (!comments.empty()) {
        critique = comments;
    } else if (approved) {
        critique = "Deliverable verified and approved.";
    } else {
        critique = "Deliverable rejected by validator without detailed comments.";
    }

    ValidationOutcome outcome;
    outcome.kind = approved ? ValidationOutcomeKind::Approved : ValidationOutcomeKind::Rejected;
    outcome.text = std::move(critique);
    return outcome;
}

std::filesystem::path validation_prompts_dir() {
    return harness::get_workspace_root() / std::string(manager::MARMEL_DIR) / "prompts";
}

ValidationBrief probe_validation_brief(const std::filesystem::path& prompts_dir,
                                       std::string_view raw_task_id) {
    ValidationBrief brief;
    const std::string_view normalized = task_id::normalize_task_id_ref(raw_task_id);
    auto valid = task_id::validate_task_id(normalized);
    if (!valid.is_ok()) {
        brief.kind = ValidationBriefKind::InvalidTaskId;
        brief.id_error = valid.err;
        return brief;
    }

    const std::string id(*valid.ok);
    const auto path = prompts_dir / (id + "-validation.md");
    brief.path = path;

    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        brief.kind = ValidationBriefKind::Unreadable;
        brief.error = ec.message();
        return brief;
    }
    if (!exists) {
        brief.kind = ValidationBriefKind::Absent;
        return brief;
    }

    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        brief.kind = ValidationBriefKind::Unreadable;
        brief.error = "could not open " + path.string();
        return brief;
    }
    std::ostringstream oss;
    oss << in.rdbuf();
    if (in.bad()) {
        brief.kind = ValidationBriefKind::Unreadable;
        brief.error = "read error on " + path.string();
        return brief;
    }

    std::string content = oss.str();
    if (text_util::trim(content).empty()) {
        brief.kind = ValidationBriefKind::Blank;
        return brief;
    }

    brief.kind = ValidationBriefKind::Present;
    brief.text = std::move(content);
    return brief;
}

ValidationBrief probe_validation_brief_for_task(std::string_view raw_task_id) {
    return probe_validation_brief(validation_prompts_dir(), raw_task_id);
}

bool has_validation_skip_record(const std::filesystem::path& prompts_dir,
                                std::string_view raw_task_id) {
    const std::string_view normalized = task_id::normalize_task_id_ref(raw_task_id);
    auto valid = task_id::validate_task_id(normalized);
    if (!valid.is_ok()) {
        return false;
    }
    const auto path = prompts_dir / (std::string(*valid.ok) + "-validation-skip.md");
    auto content = read_file_optional(path);
    if (!content.has_value()) {
        return false;
    }
    return !text_util::trim(*content).empty();
}

PlanAuditOutcome run_plan_validation(std::string_view plan_markdown,
                                     const config::Config& cfg,
                                     const async::CancelToken& token) {
    orchestrator::ScopedWorkerToken worker_token_scope(token);

    const config::SpecialistConfig* planner_cfg = find_specialist_cfg(cfg, "planner");
    const config::SpecialistConfig* validator_cfg = find_specialist_cfg(cfg, "validator");

    const bool auto_validate_enabled = [&]() {
        if (planner_cfg != nullptr && planner_cfg->enable_validator.has_value()) {
            return *planner_cfg->enable_validator;
        }
        if (validator_cfg != nullptr && validator_cfg->enable_validator.has_value()) {
            return *validator_cfg->enable_validator;
        }
        return true;
    }();
    if (!auto_validate_enabled) {
        return PlanAuditOutcome{PlanAuditOutcomeKind::Approved,
                                "Plan validation skipped (disabled)."};
    }

    const std::string& validator_prompt = prompts::validator_planner_prompt();

    std::string validator_model;
    std::string auth_token;
    auto [backend_url, val_lease] =
        runner::resolve_validator_backend_with_lease(Agent::Planner, cfg, validator_model, auth_token);
    (void)val_lease;
    llm::ChatClient val_client(backend_url, validator_model, auth_token);

    std::ostringstream brief_oss;
    brief_oss << "Proposed Execution Plan:\n```markdown\n"
              << plan_markdown
              << "\n```\n\n"
              << "Instructions:\n"
              << "1. Evaluate the plan primarily from the markdown above; only use inspection tools (`read_file`, `grep_search`, `glob`) for a quick spot-check (0-3 tool calls max) if a specific path or module reference is ambiguous.\n"
              << "2. You are an auditor: you cannot execute shell commands or modify files. Solely analyze, inspect, and evaluate the proposed plan.\n"
              << "3. Audit the plan against dynamic criteria: proper format (# Execution Plan, `- [ ] [t-xxx]`, optionally carrying a `(validate)` / `(no-validate)` directive immediately before the `(role)` hint — that directive is honoured downstream and its presence or absence is never itself a rejection reason), phase headers, atomic task granularity (no monolithic catch-all tasks), and contextual testing/verification (unit/integration tests ONLY when relevant to the project scope and deliverable — do not demand tests for docs, scripts, or simple configs).\n"
              << "4. When your verification is complete, you MUST immediately call the `leave_verdict` tool with `verdict` ('APPROVED' or 'REJECTED') and detailed `comments`.\n"
              << "5. If rejected, provide clear, actionable critique explaining what must be decomposed or fixed so the Manager can revise the plan.";
    const std::string brief = brief_oss.str();

    std::vector<std::string> mcp_servers;
    if (validator_cfg != nullptr && !validator_cfg->mcp_servers.empty()) {
        mcp_servers = validator_cfg->mcp_servers;
    } else if (planner_cfg != nullptr && !planner_cfg->mcp_servers.empty()) {
        mcp_servers = planner_cfg->mcp_servers;
    } else {
        mcp_servers = cfg.effective_specialist_mcp_servers(agent_as_str(Agent::Planner));
    }

    std::string plan_auditor_prompt = validator_prompt;
    const std::string mcp_block = prompts::format_mcp_prompt_block(cfg, mcp_servers);
    if (!mcp_block.empty()) {
        plan_auditor_prompt.append(mcp_block);
    }
    if (std::string instructions = load_project_instructions(harness::get_workspace_root());
        !instructions.empty()) {
        plan_auditor_prompt.append(instructions);
    }

    manager::ContextEngine engine =
        manager::ContextEngineFactory(cfg.max_context_tokens)
            .specialist_context(plan_auditor_prompt, brief);

    const std::vector<std::string> plan_audit_tools = {
        std::string(tool_names::TOOL_READ_FILE),
        std::string(tool_names::TOOL_GREP_SEARCH),
        std::string(tool_names::TOOL_GLOB),
        std::string(tool_names::TOOL_LEAVE_VERDICT),
        std::string(tool_names::TOOL_REBIRTH),
    };
    const std::vector<types::ToolDef> tools =
        runner::assemble_tools(Agent::Validator, &plan_audit_tools, cfg);

    const std::string val_tag = "validator-planner";
    orchestrator::ActiveWorkerGuard active_guard = orchestrator::register_active_worker_with_token(
        "validator", std::nullopt, "Auditing execution plan", token);

    std::uint64_t worker_seq = 0;
    if (auto entry = orchestrator::get_worker_entry(active_guard.key())) {
        worker_seq = entry->worker_id_seq_value;
    }
    auto journal = session::open_worker_journal(
        active_guard.key(), worker_seq, cfg.session_worker_mirror_max_messages);
    session::WorkerSeed seed;
    seed.brief = "Auditing execution plan";
    journal->record_seed(engine, seed);
    session::JournalCloseGuard journal_close(journal);
    session::ScopedWorkerJournal journal_scope(journal);

    const config::MonitoringConfig mon_cfg =
        cfg.monitoring.value_or(config::MonitoringConfig{});
    harness::monitor::HarnessMonitor monitor(std::make_shared<harness::HarnessStats>(), mon_cfg);

    const std::size_t max_rounds = [&]() {
        if (planner_cfg != nullptr && planner_cfg->max_fix_loop_rounds.has_value()) {
            return *planner_cfg->max_fix_loop_rounds;
        }
        if (validator_cfg != nullptr && validator_cfg->max_fix_loop_rounds.has_value()) {
            return *validator_cfg->max_fix_loop_rounds;
        }
        if (cfg.max_fix_loop_rounds.has_value()) {
            return *cfg.max_fix_loop_rounds;
        }
        return runner::MAX_FIX_LOOP_ROUNDS;
    }();

    runner::FixLoopBounds bounds;
    bounds.max_rounds = max_rounds;
    bounds.wall_clock_cap_secs = config::effective_manager_turn_hard_cap_secs(cfg.manager_turn_hard_cap_secs);

    std::optional<std::string> reasoning_effort;
    if (planner_cfg != nullptr) {
        reasoning_effort = normalized_reasoning_effort(planner_cfg->validator_reasoning_effort);
    }
    if (!reasoning_effort.has_value()) {
        reasoning_effort = normalized_reasoning_effort(cfg.reasoning_effort);
    }

    const llm::StreamConfig stream_cfg =
        build_validator_stream_config(cfg, validator_model, reasoning_effort);

    const harness::ToolCaller caller =
        harness::ToolCaller::for_specialist_with_tools(Agent::Validator, plan_audit_tools);
    llm::NullSink sink;

    const runner::FixLoopResult result = runner::run_fix_loop(
        val_client,
        engine,
        stream_cfg,
        tools,
        caller,
        active_guard.key(),
        monitor,
        sink,
        token,
        bounds,
        true);

    VerdictLoopOutcome outcome = decode_fix_loop_result(result);
    if (outcome.aborted || token.is_cancelled()) {
        throw std::runtime_error("Plan validation aborted by cancellation signal.");
    }
    if (outcome.exhausted) {
        async::log_warn(val_tag, "plan audit ended without a recorded verdict: " + outcome.exhaust_reason);
        return PlanAuditOutcome{PlanAuditOutcomeKind::Inconclusive, outcome.exhaust_reason};
    }
    if (outcome.verdict_recorded) {
        if (outcome.approved) {
            active_guard.set_final_status("Approved");
            return PlanAuditOutcome{PlanAuditOutcomeKind::Approved, outcome.comment};
        }
        active_guard.set_final_status("Rejected");
        return PlanAuditOutcome{PlanAuditOutcomeKind::Rejected, outcome.comment};
    }
    return PlanAuditOutcome{PlanAuditOutcomeKind::Inconclusive,
                            "Plan audit ended without recording a verdict."};
}

ValidationOutcome run_automated_validation(Agent target_agent,
                                           const IsolatedContext& ctx,
                                           std::string_view deliverable_text,
                                           const config::Config& cfg,
                                           const async::CancelToken& token,
                                           std::size_t round_index) {
    orchestrator::ScopedWorkerToken worker_token_scope(token);

    const std::filesystem::path prompts_dir = validation_prompts_dir();
    std::optional<ValidationBrief> brief;
    if (ctx.task_id.has_value()) {
        brief = probe_validation_brief(prompts_dir, *ctx.task_id);
    }

    if (ctx.task_id.has_value() && brief.has_value() &&
        brief->kind == ValidationBriefKind::InvalidTaskId) {
        std::ostringstream reason;
        reason << "Rejected task id \"" << *ctx.task_id << "\": "
               << (brief->id_error.has_value() ? brief->id_error->message() : "invalid task id")
               << ". No `-validation.md` verdict file could be located for this task, "
                  "so the deliverable was not validated.";
        async::log_error("agents.validation", reason.str());
        return ValidationOutcome{ValidationOutcomeKind::Rejected, reason.str()};
    }

    std::optional<std::string> custom_validation_prompt;
    if (brief.has_value() && brief->kind == ValidationBriefKind::Present) {
        custom_validation_prompt = brief->text;
    }

    std::optional<std::string> validation_skip_reason;
    if (brief.has_value() && brief->is_absent()) {
        validation_skip_reason = skip_record_for_task(ctx.task_id);
    }

    std::string validator_prompt;
    if (custom_validation_prompt.has_value()) {
        validator_prompt = *custom_validation_prompt;
    } else if (std::filesystem::is_directory(prompts_dir)) {
        if (validation_skip_reason.has_value()) {
            const std::string note = "Validation skipped by design: " + *validation_skip_reason;
            async::log_info("agents.validation", note);
            return ValidationOutcome{ValidationOutcomeKind::Approved, note};
        }
        std::string verdict_ref = "<task-id>-validation.md";
        if (brief.has_value() && brief->path.has_value()) {
            verdict_ref = brief->path->filename().string();
        }
        std::ostringstream reason;
        reason << "No validation verdict recorded for " << verdict_ref << " under "
               << prompts_dir.string() << ": the deliverable was not validated.";
        async::log_error("agents.validation", reason.str());
        return ValidationOutcome{ValidationOutcomeKind::Rejected, reason.str()};
    } else if (ctx.blueprint.has_value() && ctx.blueprint->validation_brief.has_value()) {
        validator_prompt = *ctx.blueprint->validation_brief;
    } else {
        validator_prompt = validator_role_prompt_for(target_agent);
    }

    std::string validator_model;
    std::string auth_token;
    auto [backend_url, val_lease] =
        runner::resolve_validator_backend_with_lease(target_agent, cfg, validator_model, auth_token);
    (void)val_lease;
    llm::ChatClient val_client(backend_url, validator_model, auth_token);

    std::ostringstream brief_oss;
    brief_oss << "Task Brief:\n" << ctx.brief << "\n\n"
              << "Specialist Deliverable:\n" << deliverable_text << "\n\n"
              << "Instructions:\n"
              << "1. Inspect the workspace and examine files using available inspection tools (`read_file`, `grep_search`, `glob`) or interactive terminal sessions (`pty_*`).\n"
              << "2. You are an auditor: you cannot execute direct shell commands (`run_command`) or modify files (`write_file`, `replace`). Solely analyze, inspect, and provide feedback.\n"
              << "3. Keep your verification focused and swift: perform a targeted spot-check of key files and evidence (aim for 2-5 tool calls) rather than exhaustive codebase exploration.\n"
              << "4. When your verification is complete (or sufficient evidence is gathered), you MUST call the `leave_verdict` tool with `verdict` ('APPROVED' or 'REJECTED') and detailed `comments`.\n"
              << "5. If advised or when context usage is high (>= 80%), call the `rebirth` tool with your intermediate findings, inspected files, and current offsets/line numbers to preserve continuity without restarting.";
    const std::string brief_text = brief_oss.str();

    std::vector<std::string> mcp_servers;
    if (const config::SpecialistConfig* vc = find_specialist_cfg(cfg, agent_as_str(Agent::Validator));
        vc != nullptr && !vc->mcp_servers.empty()) {
        mcp_servers = vc->mcp_servers;
    } else {
        mcp_servers = cfg.effective_specialist_mcp_servers(agent_as_str(target_agent));
    }

    std::string full_validator_prompt = validator_prompt;
    const std::string mcp_block = prompts::format_mcp_prompt_block(cfg, mcp_servers);
    if (!mcp_block.empty()) {
        full_validator_prompt.append(mcp_block);
    }
    if (std::string instructions = load_project_instructions(harness::get_workspace_root());
        !instructions.empty()) {
        full_validator_prompt.append(instructions);
    }

    manager::ContextEngine engine =
        manager::ContextEngineFactory(cfg.max_context_tokens)
            .specialist_context(full_validator_prompt, brief_text);

    std::optional<AgentBlueprint> custom_blueprint;
    if (custom_validation_prompt.has_value()) {
        custom_blueprint = AgentBlueprint::parse_from_markdown(*custom_validation_prompt);
    }
    const std::vector<std::string>* prompt_allowed_tools =
        custom_blueprint.has_value() ? &custom_blueprint->allowed_tools : nullptr;

    const std::vector<types::ToolDef> tools =
        runner::assemble_tools(Agent::Validator, prompt_allowed_tools, cfg);

    std::optional<std::string> clean_task_id;
    if (ctx.task_id.has_value()) {
        clean_task_id = task_id::normalize_task_id(*ctx.task_id);
    }

    const std::string worker_name = std::string("validator-") + std::string(agent_as_str(target_agent));
    const std::string val_tag = clean_task_id.has_value()
                                    ? (worker_name + "-" + *clean_task_id)
                                    : worker_name;
    const std::string audit_desc = "Auditing " + std::string(agent_as_str(target_agent))
                                   + " deliverable (round " + std::to_string(round_index) + ")";

    orchestrator::ActiveWorkerGuard active_guard = orchestrator::register_active_worker_with_token(
        worker_name,
        clean_task_id.has_value() ? std::optional<std::string_view>(*clean_task_id) : std::nullopt,
        audit_desc,
        token);

    std::uint64_t worker_seq = 0;
    if (auto entry = orchestrator::get_worker_entry(active_guard.key())) {
        worker_seq = entry->worker_id_seq_value;
    }
    auto journal = session::open_worker_journal(
        active_guard.key(), worker_seq, cfg.session_worker_mirror_max_messages);
    session::WorkerSeed seed;
    seed.brief = audit_desc;
    journal->record_seed(engine, seed);
    session::JournalCloseGuard journal_close(journal);
    session::ScopedWorkerJournal journal_scope(journal);

    const config::MonitoringConfig mon_cfg =
        cfg.monitoring.value_or(config::MonitoringConfig{});
    harness::monitor::HarnessMonitor monitor(std::make_shared<harness::HarnessStats>(), mon_cfg);

    const harness::ToolCaller caller =
        prompt_allowed_tools != nullptr
            ? harness::ToolCaller::for_specialist_with_tools(Agent::Validator, *prompt_allowed_tools)
            : harness::ToolCaller::for_specialist(Agent::Validator);

    const config::SpecialistConfig* target_cfg = find_specialist_cfg(cfg, agent_as_str(target_agent));
    const config::SpecialistConfig* validator_cfg = find_specialist_cfg(cfg, agent_as_str(Agent::Validator));

    const std::size_t max_rounds = [&]() {
        if (target_cfg != nullptr && target_cfg->max_fix_loop_rounds.has_value()) {
            return *target_cfg->max_fix_loop_rounds;
        }
        if (validator_cfg != nullptr && validator_cfg->max_fix_loop_rounds.has_value()) {
            return *validator_cfg->max_fix_loop_rounds;
        }
        if (cfg.max_fix_loop_rounds.has_value()) {
            return *cfg.max_fix_loop_rounds;
        }
        return runner::MAX_FIX_LOOP_ROUNDS;
    }();

    runner::FixLoopBounds bounds;
    bounds.max_rounds = max_rounds;
    bounds.wall_clock_cap_secs = config::effective_manager_turn_hard_cap_secs(cfg.manager_turn_hard_cap_secs);

    std::optional<std::string> reasoning_effort;
    if (target_cfg != nullptr) {
        reasoning_effort = normalized_reasoning_effort(target_cfg->validator_reasoning_effort);
    }
    if (!reasoning_effort.has_value()) {
        reasoning_effort = normalized_reasoning_effort(cfg.reasoning_effort);
    }

    const llm::StreamConfig stream_cfg =
        build_validator_stream_config(cfg, validator_model, reasoning_effort);

    llm::NullSink sink;
    const runner::FixLoopResult result = runner::run_fix_loop(
        val_client,
        engine,
        stream_cfg,
        tools,
        caller,
        active_guard.key(),
        monitor,
        sink,
        token,
        bounds,
        true);

    VerdictLoopOutcome outcome = decode_fix_loop_result(result);
    if (outcome.aborted || token.is_cancelled()) {
        active_guard.set_final_status("Aborted");
        return ValidationOutcome{
            ValidationOutcomeKind::Aborted,
            "Validation aborted by cancellation signal.",
        };
    }
    if (outcome.exhausted) {
        async::log_warn(worker_name,
                        std::string("validator-") + std::string(agent_as_str(target_agent)) +
                            " validation pass exhausted its bounds: " + outcome.exhaust_reason);
        active_guard.set_final_status("Rejected (bounds exhausted)");
        return ValidationOutcome{ValidationOutcomeKind::Rejected, outcome.exhaust_reason};
    }

    debug_log::log_validation_verdict(agent_as_str(target_agent), outcome.approved, outcome.comment);
    active_guard.set_final_status(outcome.approved ? "Approved" : "Rejected");
    return ValidationOutcome{
        outcome.approved ? ValidationOutcomeKind::Approved : ValidationOutcomeKind::Rejected,
        std::move(outcome.comment),
    };
}

} // namespace marmel::agents::validation

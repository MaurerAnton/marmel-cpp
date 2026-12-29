// SPDX-License-Identifier: AGPL-3.0-only
// UI helper utilities: UTF-8 chunking, active subtasks & plan summaries,
// abort/reset command classifiers, error categorization, and registry-to-UI row projection.
// Rust origin: src/ui/helpers.rs.
#include "marmel/ui/helpers.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <iomanip>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/agents/catalog.hpp"
#include "marmel/agents/roles.hpp"
#include "marmel/config.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/harness/workspace.hpp"
#include "marmel/markers.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/plan_parse.hpp"
#include "marmel/prompts.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_args.hpp"
#include "marmel/ui/session.hpp"

namespace marmel::ui {
namespace {

std::string format_elapsed_secs_human(std::uint64_t total_secs) {
    if (total_secs < 60) {
        return std::to_string(total_secs) + "s";
    }
    if (total_secs < 3600) {
        std::uint64_t mins = total_secs / 60;
        std::uint64_t secs = total_secs % 60;
        return std::to_string(mins) + "m" + std::to_string(secs) + "s";
    }
    std::uint64_t hours = total_secs / 3600;
    std::uint64_t rem = total_secs % 3600;
    std::uint64_t mins = rem / 60;
    std::uint64_t secs = rem % 60;
    return std::to_string(hours) + "h" + std::to_string(mins) + "m" + std::to_string(secs) + "s";
}

std::string format_wall_hms(std::uint64_t wall_ms) {
    std::uint64_t secs_of_day = (wall_ms / 1000ULL) % 86400ULL;
    std::uint64_t h = secs_of_day / 3600ULL;
    std::uint64_t m = (secs_of_day % 3600ULL) / 60ULL;
    std::uint64_t s = secs_of_day % 60ULL;
    std::ostringstream oss;
    oss << std::setfill('0') << std::setw(2) << h << ':'
        << std::setw(2) << m << ':' << std::setw(2) << s;
    return oss.str();
}

std::string global_active_subtasks_string() {
    auto all = orchestrator::list_all_workers();
    std::vector<orchestrator::WorkerEntry> active;
    std::vector<orchestrator::WorkerEntry> completed;
    for (auto& e : all) {
        if (e.is_active) {
            active.push_back(std::move(e));
        } else {
            completed.push_back(std::move(e));
        }
    }
    if (active.empty() && completed.empty()) {
        return "None";
    }
    std::sort(active.begin(), active.end(),
              [](const orchestrator::WorkerEntry& a, const orchestrator::WorkerEntry& b) {
                  return a.key < b.key;
              });
    std::sort(completed.begin(), completed.end(),
              [](const orchestrator::WorkerEntry& a, const orchestrator::WorkerEntry& b) {
                  std::uint64_t sa = a.completed_seq.value_or(UINT64_MAX);
                  std::uint64_t sb = b.completed_seq.value_or(UINT64_MAX);
                  return sb < sa;
              });

    std::string out;
    auto now = std::chrono::steady_clock::now();
    if (!active.empty()) {
        out += "Active Background Subagents:\n";
        for (const auto& e : active) {
            const auto& info = e.info;
            auto elapsed_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - info.started_at).count();
            std::uint64_t elapsed_secs =
                elapsed_ms > 0 ? static_cast<std::uint64_t>(elapsed_ms / 1000) : 0;
            std::string dur = format_elapsed_secs_human(elapsed_secs);
            std::string tid = info.task_id.value_or(e.key);
            std::string start_wall = format_wall_hms(info.started_wall_ms);
            std::string status = orchestrator::worker_pause::is_paused(e.key)
                                     ? ("Pause requested (resume_subagent to continue); " + info.status)
                                     : info.status;
            out += "- Tool Call ID: " + tid + "\n";
            out += "  Subagent Tag: " + e.key + "\n";
            out += "  Address This Worker With: " + e.key + "\n";
            out += "  Subagent: " + info.agent_name + "\n";
            out += "  Status: " + status + "\n";
            out += "  Task Prompt: " + info.prompt + "\n";
            out += "  Started At: " + start_wall + " (running for " + dur + ", " +
                   std::to_string(elapsed_secs) + " total seconds)\n";
            out += "  Implementation Turns: " + std::to_string(info.implementation_turns) + "\n";
            out += "  Validation Rounds: " + std::to_string(info.validation_rounds) + "\n";
            if (info.latest_validator_feedback.has_value()) {
                std::string fb = std::string(
                    text_util::truncate_with_ellipsis(text_util::trim(*info.latest_validator_feedback), 300));
                std::replace(fb.begin(), fb.end(), '\n', ' ');
                out += "  Latest Validator Feedback: \"" + fb + "\"\n";
            } else {
                out += "  Latest Validator Feedback: None\n";
            }
            out += "\n";
        }
    } else if (!completed.empty()) {
        out += "Active Background Subagents: None (no subagents currently running)\n\n";
    }

    if (!completed.empty()) {
        out += "Recently Completed Subagents:\n";
        for (const auto& e : completed) {
            const auto& info = e.info;
            std::uint64_t dur_secs = 0;
            if (e.completed_at.has_value()) {
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              *e.completed_at - info.started_at)
                              .count();
                if (ms > 0) dur_secs = static_cast<std::uint64_t>(ms / 1000);
            } else if (e.completed_wall_ms.has_value() && e.completed_wall_ms >= info.started_wall_ms) {
                dur_secs = (*e.completed_wall_ms - info.started_wall_ms) / 1000ULL;
            }
            std::string dur = format_elapsed_secs_human(dur_secs);
            std::string tid = info.task_id.value_or(info.agent_name);
            std::string start_wall = format_wall_hms(info.started_wall_ms);
            std::string finish_wall =
                format_wall_hms(e.completed_wall_ms.value_or(info.started_wall_ms));
            out += "- Tool Call ID: " + tid + "\n";
            out += "  Subagent: " + info.agent_name + "\n";
            out += "  Status: " + info.status + "\n";
            out += "  Task Prompt: " + info.prompt + "\n";
            out += "  Started At: " + start_wall + "\n";
            out += "  Finished At: " + finish_wall + " (total duration: " + dur + ")\n";
            out += "  Implementation Turns: " + std::to_string(info.implementation_turns) + "\n";
            out += "  Validation Rounds: " + std::to_string(info.validation_rounds) + "\n";
            if (info.latest_validator_feedback.has_value()) {
                std::string fb = std::string(
                    text_util::truncate_with_ellipsis(text_util::trim(*info.latest_validator_feedback), 300));
                std::replace(fb.begin(), fb.end(), '\n', ' ');
                out += "  Latest Validator Feedback: \"" + fb + "\"\n";
            } else {
                out += "  Latest Validator Feedback: None\n";
            }
            out += "\n";
        }
    }
    return out;
}

std::string render_plan_step(const plan_parse::TaskLine& task) {
    std::string step;
    if (task.task_id.has_value()) {
        step += "[" + *task.task_id + "]";
    }
    std::string_view body = text_util::trim(task.description_body);
    if (!body.empty()) {
        if (!step.empty()) step.push_back(' ');
        step.append(body);
    }
    if (task.role_hint.has_value()) {
        if (!step.empty()) step.push_back(' ');
        step.push_back('(');
        step.append(*task.role_hint);
        step.push_back(')');
    }
    return step;
}

bool submission_is_single_line_impl(std::string_view line) noexcept {
    std::string_view t = text_util::trim(line);
    return t.find('\n') == std::string_view::npos && t.find('\r') == std::string_view::npos;
}

std::pair<std::string, std::optional<std::string>> subagent_row_name(
    agents::Agent agent,
    std::optional<std::string_view> task) {
    std::optional<std::string> clean_task;
    if (task.has_value()) {
        std::string_view norm = task_id::normalize_task_id_ref(*task);
        if (!norm.empty()) {
            clean_task = std::string(norm);
        }
    }
    std::string name(agents::agent_as_str(agent));
    if (clean_task.has_value()) {
        name += "-" + *clean_task;
    }
    return {std::move(name), std::move(clean_task)};
}

bool entry_is_registering(const orchestrator::WorkerEntry& entry) {
    return entry.info.agent_name != entry.key;
}

std::string natural_key_of(const orchestrator::WorkerEntry& entry) {
    auto pos = entry.key.find('#');
    if (pos == std::string::npos) return entry.key;
    return entry.key.substr(0, pos);
}

bool entry_is_disambiguated(const orchestrator::WorkerEntry& entry) {
    auto pos = entry.key.find('#');
    return pos != std::string::npos && pos + 1 < entry.key.size();
}

void apply_registry_entry(SubagentDetail& row, const orchestrator::WorkerEntry& entry) {
    row.name = entry.key;
    row.task_id = entry.info.task_id;
    if (!entry.info.prompt.empty()) {
        row.prompt = entry.info.prompt;
    }
    row.is_active = entry.is_active;
    std::size_t tokens =
        entry.is_active ? entry.info.context_tokens
                        : std::max(entry.last_tokens, entry.info.context_tokens);
    if (tokens > 0) {
        row.context_tokens = tokens;
    }
    if (entry.is_active) {
        row.started_at = entry.info.started_at;
    } else {
        row.started_at = std::nullopt;
        if (entry.completed_at.has_value()) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          *entry.completed_at - entry.info.started_at)
                          .count();
            row.worked_duration = std::chrono::milliseconds(ms > 0 ? ms : 0);
        } else if (entry.completed_wall_ms.has_value() &&
                   entry.completed_wall_ms >= entry.info.started_wall_ms) {
            row.worked_duration = std::chrono::milliseconds(
                *entry.completed_wall_ms - entry.info.started_wall_ms);
        }
    }
    if (!row.last_activity_at.has_value()) {
        row.last_activity_at = std::chrono::steady_clock::now();
    }
    if (entry.is_active) {
        if (entry.queue_position.has_value()) {
            row.queue = QueueState{entry.queue_position->position, entry.queue_position->of};
        }
    } else {
        row.queue = std::nullopt;
        row.paused = false;
    }
    if (!entry.info.status.empty()) {
        row.status_label = entry.info.status;
    } else if (!entry.is_active) {
        row.status_label = std::nullopt;
    }
    row.implementation_turns = entry.info.implementation_turns;
    row.validation_rounds = entry.info.validation_rounds;
    row.latest_validator_feedback = entry.info.latest_validator_feedback;
}

struct RowSignature {
    std::string name;
    bool is_active = false;
    bool paused = false;
    std::size_t context_tokens = 0;
    std::optional<std::pair<std::size_t, std::size_t>> queue;

    bool operator==(const RowSignature& o) const = default;
};

std::vector<RowSignature> subagent_row_signature(const std::vector<SubagentDetail>& rows) {
    std::vector<RowSignature> sigs;
    sigs.reserve(rows.size());
    for (const auto& row : rows) {
        RowSignature s;
        s.name = row.name;
        s.is_active = row.is_active;
        s.paused = row.paused;
        s.context_tokens = row.context_tokens;
        if (row.queue.has_value()) {
            s.queue = std::make_pair(row.queue->position, row.queue->of);
        }
        sigs.push_back(std::move(s));
    }
    return sigs;
}

std::string plan_unknown_section(const manager::Plan& plan, std::string_view warning) {
    std::string out;
    out += "\n## Execution Plan State: UNKNOWN (fail-closed)\n";
    out += "The on-disk execution plan at `" + plan.plan_path().string() +
           "` could not be read or parsed:\n";
    out += std::string(warning) + "\n";
    out += "The plan state is UNKNOWN: do NOT treat the plan as complete, do NOT assume no work is "
           "pending, and do NOT re-run finished work. Re-read that plan file directly (or ask the "
           "user) before deciding what to do next.\n";
    return out;
}

std::pair<std::string, std::optional<std::string>> plan_prompt_section(
    const manager::Plan& plan) {
    auto gate = session_runner::read_plan_gate(plan);
    if (gate.kind == session_runner::PlanGateKind::NoPlan) {
        return {std::string{}, std::nullopt};
    }
    if (gate.kind == session_runner::PlanGateKind::Error) {
        std::string warning = gate.error.empty()
                                  ? ("execution plan at " + plan.plan_path().string() +
                                     " could not be read — plan state is UNKNOWN, NOT 'all tasks done'")
                                  : gate.error;
        return {std::string{}, std::move(warning)};
    }
    std::string err;
    auto content_opt = plan.read(&err);
    if (!content_opt.has_value() && err.empty()) {
        return {std::string{}, std::nullopt};
    }
    if (content_opt.has_value()) {
        std::string_view trimmed = text_util::trim(*content_opt);
        if (!trimmed.empty()) {
            std::string section =
                "\n## Active Execution Plan (`.marmel/execution_plan.md`)\n"
                "There is an existing execution plan already active on disk:\n"
                "```markdown\n";
            section.append(trimmed);
            section +=
                "\n```\n"
                "Do NOT call `create_plan` unless you explicitly intend to overwrite the plan. "
                "Proceed directly with `delegate_task` to execute any remaining unchecked "
                "`- [ ] [t-xxx]` tasks, honouring each line's optional `(validate)` / "
                "`(no-validate)` directive where present.\n";
            return {std::move(section), std::nullopt};
        }
        return {std::string{}, std::nullopt};
    }
    std::string warning =
        "execution plan at " + plan.plan_path().string() + " could not be read: " +
        (err.empty() ? "I/O error" : err) + " — plan state is UNKNOWN, NOT 'all tasks done'";
    return {std::string{}, std::move(warning)};
}

std::string truncate_reason(std::string_view raw, std::size_t max_len) {
    std::string_view s = text_util::trim(raw);
    std::string_view head = text_util::truncate_chars(s, max_len);
    if (head.size() == s.size()) {
        return std::string(s);
    }
    std::string truncated(head);
    auto last_space = truncated.rfind(' ');
    if (last_space != std::string::npos) {
        std::string_view prefix(truncated.data(), last_space);
        if (text_util::utf8_char_count(prefix) > (max_len * 2 / 3)) {
            truncated.resize(last_space);
        }
    }
    truncated += "...";
    return truncated;
}

} // namespace

std::string format_active_subtasks(const std::vector<SubagentDetail>& subagents) {
    std::string global_active = global_active_subtasks_string();
    if (global_active != "None" && !text_util::trim(global_active).empty()) {
        return global_active;
    }
    std::vector<const SubagentDetail*> active;
    for (const auto& s : subagents) {
        if (s.is_active) {
            active.push_back(&s);
        }
    }
    if (active.empty()) {
        return "None";
    }
    auto now = std::chrono::steady_clock::now();
    std::string out;
    for (const SubagentDetail* s : active) {
        std::uint64_t elapsed_secs = 0;
        if (s->started_at.has_value()) {
            auto diff = std::chrono::duration_cast<std::chrono::seconds>(now - *s->started_at).count();
            if (diff > 0) elapsed_secs = static_cast<std::uint64_t>(diff);
        }
        std::string task_id_str = s->task_id.value_or(s->name);
        std::string prompt_str = s->prompt.empty() ? std::string("None") : s->prompt;
        out += "- Tool Call ID: " + task_id_str + "\n";
        out += "  Subagent: " + s->name + "\n";
        out += "  Task Prompt: " + prompt_str + "\n";
        out += "  Running For: " + std::to_string(elapsed_secs) + " seconds\n\n";
    }
    return out;
}

std::string format_plan_progress_summary(std::string_view plan_content) {
    std::string_view trimmed = text_util::trim(plan_content);
    if (trimmed.empty() || plan_content == "None") {
        return "No active execution plan on disk.";
    }

    std::vector<std::string> completed_tasks;
    std::vector<std::string> in_progress_tasks;
    std::vector<std::string> pending_tasks;

    auto active_workers = orchestrator::list_active_workers();
    auto now = std::chrono::steady_clock::now();

    for (const auto& task : plan_parse::parse_tasks(plan_content)) {
        std::string clean_line = render_plan_step(task);
        if (task.checkbox == plan_parse::CheckboxState::Checked) {
            completed_tasks.push_back(std::move(clean_line));
        } else {
            std::optional<std::pair<std::string, std::string>> matched_active;
            if (task.task_id.has_value()) {
                std::string lower = text_util::to_ascii_lower(*task.task_id);
                for (const auto& w : active_workers) {
                    if (w.info.task_id.has_value()) {
                        std::string wtid = text_util::to_ascii_lower(*w.info.task_id);
                        if (wtid == lower) {
                            auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  now - w.info.started_at)
                                                  .count();
                            std::uint64_t secs =
                                elapsed_ms > 0 ? static_cast<std::uint64_t>(elapsed_ms / 1000) : 0;
                            matched_active = {w.info.agent_name, format_elapsed_secs_human(secs)};
                            break;
                        }
                    }
                }
            }
            if (matched_active.has_value()) {
                in_progress_tasks.push_back(clean_line + " (Assigned to: " +
                                            matched_active->first + ", Running: " +
                                            matched_active->second + ")");
            } else {
                pending_tasks.push_back(std::move(clean_line));
            }
        }
    }

    std::size_t total_tasks = completed_tasks.size() + in_progress_tasks.size() + pending_tasks.size();
    if (total_tasks == 0) {
        return "Execution plan contains no checklist items ([ ] or [x]).";
    }

    std::uint64_t completion_pct = static_cast<std::uint64_t>(
        std::llround((static_cast<double>(completed_tasks.size()) /
                      static_cast<double>(total_tasks)) *
                     100.0));

    std::string summary;
    if (auto start_opt = manager::get_plan_start_instant(); start_opt.has_value()) {
        auto diff = std::chrono::duration_cast<std::chrono::seconds>(now - *start_opt).count();
        std::uint64_t elapsed_secs = diff > 0 ? static_cast<std::uint64_t>(diff) : 0;
        auto sys_now = std::chrono::system_clock::now();
        std::time_t tt = std::chrono::system_clock::to_time_t(sys_now);
        std::tm tm_val{};
#if defined(_WIN32)
        localtime_s(&tm_val, &tt);
#else
        localtime_r(&tt, &tm_val);
#endif
        std::ostringstream wall_ss;
        wall_ss << std::setfill('0') << std::setw(2) << tm_val.tm_hour << ':'
                << std::setw(2) << tm_val.tm_min << ':' << std::setw(2) << tm_val.tm_sec;
        summary += "Plan Started At: " + wall_ss.str() + " (running for " +
                   format_elapsed_secs_human(elapsed_secs) + ", " +
                   std::to_string(elapsed_secs) + " total seconds)\n";
    }

    summary += "Overall Progress: " + std::to_string(completed_tasks.size()) + "/" +
               std::to_string(total_tasks) + " tasks completed (" +
               std::to_string(completion_pct) + "%)\n\n";

    if (!completed_tasks.empty()) {
        summary += "### Completed Steps (" + std::to_string(completed_tasks.size()) + "/" +
                   std::to_string(total_tasks) + "):\n";
        for (const auto& t : completed_tasks) {
            summary += "- " + t + "\n";
        }
        summary += "\n";
    }
    if (!in_progress_tasks.empty()) {
        summary += "### Currently In Progress (" + std::to_string(in_progress_tasks.size()) + "/" +
                   std::to_string(total_tasks) + "):\n";
        for (const auto& t : in_progress_tasks) {
            summary += "- " + t + "\n";
        }
        summary += "\n";
    }
    if (!pending_tasks.empty()) {
        summary += "### Pending Steps (" + std::to_string(pending_tasks.size()) + "/" +
                   std::to_string(total_tasks) + "):\n";
        for (const auto& t : pending_tasks) {
            summary += "- " + t + "\n";
        }
    }
    return std::string(text_util::trim(summary));
}

std::pair<std::string, std::optional<std::string>> load_system_prompt_with_plan_and_warning(
    const config::Config& cfg, const manager::Plan& plan) {
    std::string raw_content;
    if (std::filesystem::exists(cfg.system_prompt_path)) {
        std::ifstream ifs(cfg.system_prompt_path, std::ios::binary);
        if (ifs) {
            std::ostringstream oss;
            oss << ifs.rdbuf();
            raw_content = oss.str();
        } else {
            raw_content = prompts::system_prompt();
        }
    } else {
        raw_content = prompts::system_prompt();
    }
    // Normalize CRLF -> LF
    std::string content;
    content.reserve(raw_content.size());
    for (std::size_t i = 0; i < raw_content.size(); ++i) {
        if (raw_content[i] == '\r' && i + 1 < raw_content.size() && raw_content[i + 1] == '\n') {
            continue;
        }
        content.push_back(raw_content[i]);
    }

    std::string env_block = prompts::format_environment_block();
    std::string prompt = content + "\n\n" + env_block + "\n";

    if (cfg.base_prompt.has_value()) {
        std::string_view trimmed = text_util::trim(*cfg.base_prompt);
        if (!trimmed.empty()) {
            if (trimmed.starts_with('#')) {
                prompt += "\n";
                prompt.append(trimmed);
                prompt += "\n";
            } else {
                prompt += "\n## Machine Specific Guidance\n";
                prompt.append(trimmed);
                prompt += "\n";
            }
        }
    }

    if (auto capacity_opt = config::effective_parallel_capacity(cfg); capacity_opt.has_value()) {
        std::size_t capacity = *capacity_opt;
        if (capacity == 1) {
            prompt +=
                "\n## Single-Session Backend Scheduling (`max_sessions = 1`)\n"
                "The active LLM backend is configured with `max_sessions = 1` (a single inference slot). "
                "To preserve KV-cache prefix locality and avoid turn-by-turn prompt eviction across concurrent subagents, "
                "**you MUST schedule `delegate_task` calls sequentially: emit ONLY ONE `delegate_task` call per turn** "
                "and wait for that specialist to complete before delegating the next pending task.\n";
        } else {
            prompt += "\n## Parallel Task Scheduling (Capacity: " + std::to_string(capacity) +
                      " concurrent slots)\n"
                      "The LLM backend infrastructure is configured to handle up to " +
                      std::to_string(capacity) +
                      " concurrent session(s) in parallel. "
                      "When multiple pending execution plan tasks are independent (do not depend on each other's outputs), "
                      "**you SHOULD schedule up to " +
                      std::to_string(capacity) +
                      " `delegate_task` calls in parallel per turn** to maximize throughput. "
                      "Do NOT emit more than " +
                      std::to_string(capacity) +
                      " concurrent `delegate_task` calls in a single turn to avoid queue congestion.\n";
        }
    }

    auto mcp_servers = cfg.effective_orchestration_mcp_servers();
    std::string mcp_block = prompts::format_mcp_prompt_block(cfg, mcp_servers);
    if (!mcp_block.empty()) {
        prompt += mcp_block;
    }

    auto git_ws = harness::workspace::detect_git_workspace(harness::get_workspace_root());
    std::string git_block = config::git_prompt_block(git_ws, cfg.git_workflow_policy);
    if (!git_block.empty()) {
        prompt += git_block;
    }

    std::string instructions = agents::load_project_instructions(harness::get_workspace_root());
    if (!instructions.empty()) {
        prompt += instructions;
    }

    auto [plan_section, warning] = plan_prompt_section(plan);
    if (warning.has_value()) {
        async::log_warn("marmel::ui::helpers", *warning);
        prompt += plan_unknown_section(plan, *warning);
    } else {
        prompt += plan_section;
    }
    return {std::move(prompt), std::move(warning)};
}

std::string format_tool_call_display(std::string_view name, const Json& args_val) {
    return tool_args::preview_tool_call(name, args_val);
}

std::vector<std::string_view> chunk_utf8(std::string_view s, std::size_t max_bytes) {
    if (s.empty()) return {};
    if (max_bytes == 0) max_bytes = 1;
    std::vector<std::string_view> chunks;
    std::size_t start = 0;
    while (start < s.size()) {
        std::size_t end = std::min(start + max_bytes, s.size());
        while (end > start && !text_util::is_char_boundary(s, end)) {
            --end;
        }
        if (end == start) {
            std::size_t pos = start;
            (void)text_util::next_utf8_codepoint(s, pos);
            end = pos > start ? pos : std::min(start + 1, s.size());
        }
        chunks.push_back(s.substr(start, end - start));
        start = end;
    }
    return chunks;
}

bool submission_is_single_line(std::string_view line) noexcept {
    return submission_is_single_line_impl(line);
}

bool is_abort_command(std::string_view line) noexcept {
    if (!submission_is_single_line_impl(line)) return false;
    std::string_view t = text_util::trim(line);
    return text_util::eq_ignore_ascii_case(t, "/abort") ||
           text_util::eq_ignore_ascii_case(t, "/exit") ||
           text_util::eq_ignore_ascii_case(t, "/quit") ||
           text_util::eq_ignore_ascii_case(t, "/q") ||
           text_util::eq_ignore_ascii_case(t, ":q") ||
           text_util::eq_ignore_ascii_case(t, ":q!") ||
           text_util::eq_ignore_ascii_case(t, "/stop") ||
           text_util::eq_ignore_ascii_case(t, "/cancel");
}

bool is_bare_abort_word(std::string_view line) noexcept {
    if (!submission_is_single_line_impl(line)) return false;
    std::string_view t = text_util::trim(line);
    return text_util::eq_ignore_ascii_case(t, "stop") ||
           text_util::eq_ignore_ascii_case(t, "cancel") ||
           text_util::eq_ignore_ascii_case(t, "exit") ||
           text_util::eq_ignore_ascii_case(t, "quit") ||
           text_util::eq_ignore_ascii_case(t, "q") ||
           text_util::eq_ignore_ascii_case(t, "abort");
}

bool is_legacy_abort_command(std::string_view line) noexcept {
    if (!submission_is_single_line_impl(line)) return false;
    if (is_abort_command(line)) return true;
    std::string_view t = text_util::trim(line);
    return text_util::eq_ignore_ascii_case(t, "stop") ||
           text_util::eq_ignore_ascii_case(t, "cancel") ||
           text_util::eq_ignore_ascii_case(t, "exit") ||
           text_util::eq_ignore_ascii_case(t, "quit") ||
           text_util::eq_ignore_ascii_case(t, "abort");
}

bool is_abort_for_renderer(const Renderer& renderer, std::string_view line) noexcept {
    if (renderer.gates_destructive_commands()) {
        return is_abort_command(line);
    }
    return is_legacy_abort_command(line);
}

bool is_reset_command(std::string_view line) noexcept {
    if (!submission_is_single_line_impl(line)) return false;
    std::string_view t = text_util::trim(line);
    return text_util::eq_ignore_ascii_case(t, "/reset") ||
           text_util::eq_ignore_ascii_case(t, "/reset_plan") ||
           text_util::eq_ignore_ascii_case(t, "/reset-plan") ||
           text_util::eq_ignore_ascii_case(t, "/clear_plan") ||
           text_util::eq_ignore_ascii_case(t, "/clear-plan") ||
           text_util::eq_ignore_ascii_case(t, "/reset_execution_plan");
}

void handle_reset_command(Renderer& renderer,
                          manager::ContextEngine& ctx,
                          const config::Config& /*cfg*/,
                          const manager::Plan& plan,
                          std::vector<SubagentDetail>& subagents,
                          UiTranscript& transcript) {
    plan.clear();
    transcript.clear();
    subagents.clear();
    renderer.on_event(Event::message("Execution plan has been cleared and reset by user."));
    renderer.on_event(Event::status("Execution plan reset"));
    (void)renderer.flush();
    ctx.append(types::Message::user(
        "[System] User executed /reset. The execution plan has been removed from disk. "
        "Return to Conversational phase."));
}

std::string_view classify_llm_error(std::string_view err_msg) noexcept {
    std::string lower = text_util::to_ascii_lower(err_msg);
    if (lower.find("content_filter") != std::string::npos) {
        return "content_filter";
    }
    if (lower.find("http") != std::string::npos || lower.find("status") != std::string::npos ||
        lower.find("503") != std::string::npos || lower.find("429") != std::string::npos) {
        return "http";
    }
    if (lower.find("transport") != std::string::npos ||
        lower.find("connection") != std::string::npos) {
        return "connectivity";
    }
    if (lower.find("timeout") != std::string::npos) {
        return "timeout";
    }
    if (lower.find("stream") != std::string::npos || lower.find("sse") != std::string::npos) {
        return "stream";
    }
    return "unknown";
}

std::optional<orchestrator::WorkerEntry> registry_entry_for_event(
    agents::Agent agent, std::optional<std::string_view> task) {
    std::string_view agent_name = agents::agent_as_str(agent);
    std::optional<std::string> clean_task;
    if (task.has_value()) {
        std::string_view norm = task_id::normalize_task_id_ref(*task);
        if (!norm.empty()) clean_task = std::string(norm);
    }
    std::optional<orchestrator::WorkerEntry> collided;
    for (const auto& entry : orchestrator::list_all_workers()) {
        if (!entry_is_registering(entry)) continue;
        if (!text_util::eq_ignore_ascii_case(entry.info.agent_name, agent_name)) continue;
        bool task_matches = false;
        if (entry.info.task_id.has_value() && clean_task.has_value()) {
            task_matches = task_id::normalize_task_id_ref(*entry.info.task_id) == *clean_task;
        } else if (!entry.info.task_id.has_value() && !clean_task.has_value()) {
            task_matches = true;
        }
        if (!task_matches) continue;
        if (!entry_is_disambiguated(entry)) {
            return entry;
        }
        if (!collided.has_value()) {
            collided = entry;
        }
    }
    return collided;
}

bool project_subagent_rows(std::vector<SubagentDetail>& subagents) {
    auto before = subagent_row_signature(subagents);
    std::vector<SubagentDetail> previous = std::move(subagents);
    subagents.clear();

    std::vector<orchestrator::WorkerEntry> entries;
    for (auto& entry : orchestrator::list_all_workers()) {
        if (entry_is_registering(entry)) {
            entries.push_back(std::move(entry));
        }
    }

    std::set<std::string> live_plain;
    for (const auto& entry : entries) {
        if (!entry_is_disambiguated(entry) && entry.is_active) {
            live_plain.insert(entry.key);
        }
    }

    std::vector<SubagentDetail> projected;
    std::vector<std::pair<std::string, std::vector<std::string>>> carried_logs;

    for (const auto& entry : entries) {
        bool redundant =
            entry_is_disambiguated(entry) && live_plain.count(natural_key_of(entry)) > 0;
        if (redundant) {
            auto it = std::find_if(previous.begin(), previous.end(),
                                   [&](const SubagentDetail& r) { return r.name == entry.key; });
            if (it != previous.end() && !it->logs.empty()) {
                carried_logs.emplace_back(natural_key_of(entry), it->logs);
            }
            continue;
        }
        SubagentDetail row;
        auto it = std::find_if(previous.begin(), previous.end(),
                               [&](const SubagentDetail& r) { return r.name == entry.key; });
        if (it != previous.end()) {
            row = *it;
        } else {
            row.name = entry.key;
            row.last_activity_at = std::chrono::steady_clock::now();
        }
        apply_registry_entry(row, entry);
        projected.push_back(std::move(row));
    }

    for (const auto& [natural_key, logs] : carried_logs) {
        auto it = std::find_if(projected.begin(), projected.end(),
                               [&](const SubagentDetail& r) { return r.name == natural_key; });
        if (it != projected.end()) {
            it->logs.insert(it->logs.end(), logs.begin(), logs.end());
        } else {
            async::log_debug("marmel::ui::helpers",
                             "suppressed a duplicate subagent row but found no row to fold its log lines into");
        }
    }

    subagents = std::move(projected);
    return before != subagent_row_signature(subagents);
}

std::string subagent_row_badge(const SubagentDetail& row) {
    if (auto pos = row.name.find('#'); pos != std::string::npos) {
        std::string handle = row.name.substr(pos + 1);
        if (!handle.empty()) {
            return "Dup #" + handle;
        }
    }
    auto dash = row.name.find('-');
    std::string_view head = dash == std::string::npos ? std::string_view(row.name)
                                                      : std::string_view(row.name).substr(0, dash);
    if (text_util::eq_ignore_ascii_case(head, "validator")) {
        return "Audit";
    }
    if (auto entry = orchestrator::get_worker_entry(row.name); entry.has_value()) {
        if (auto pos = entry->key.find('#'); pos != std::string::npos) {
            std::string handle = entry->key.substr(pos + 1);
            if (!handle.empty()) {
                return "Dup #" + handle;
            }
        }
        auto edash = entry->info.agent_name.find('-');
        std::string_view ehead = edash == std::string::npos
                                     ? std::string_view(entry->info.agent_name)
                                     : std::string_view(entry->info.agent_name).substr(0, edash);
        if (text_util::eq_ignore_ascii_case(ehead, "validator")) {
            return "Audit";
        }
    }
    return {};
}

std::optional<SubagentDetail> subagent_row_for_registry_key(std::string_view key) {
    for (const auto& entry : orchestrator::list_all_workers()) {
        if (entry.key == key) {
            if (!entry_is_registering(entry)) return std::nullopt;
            SubagentDetail row;
            row.name = entry.key;
            apply_registry_entry(row, entry);
            return row;
        }
    }
    return std::nullopt;
}

void update_subagent_lifecycle(std::vector<SubagentDetail>& subagents,
                               const orchestrator::DelegationEvent& ev) {
    const bool started = ev.kind == orchestrator::DelegationEventKind::Started;
    std::optional<std::string_view> task_view;
    if (ev.task.has_value()) task_view = *ev.task;
    auto entry = registry_entry_for_event(ev.agent, task_view);

    std::string name;
    std::optional<std::string> clean_task;
    if (entry.has_value()) {
        name = entry->key;
        if (entry->info.task_id.has_value()) {
            std::string_view norm = task_id::normalize_task_id_ref(*entry->info.task_id);
            if (!norm.empty()) clean_task = std::string(norm);
        }
    } else {
        auto [derived_name, derived_task] = subagent_row_name(ev.agent, task_view);
        name = std::move(derived_name);
        clean_task = std::move(derived_task);
    }
    std::string task_str = clean_task.value_or("");
    std::string log_entry = started ? ("started task " + task_str)
                                    : ("completed task " + task_str);
    std::size_t active_tokens = 0;
    if (entry.has_value()) {
        active_tokens = entry->is_active ? entry->info.context_tokens
                                         : std::max(entry->last_tokens, entry->info.context_tokens);
    }
    auto now = std::chrono::steady_clock::now();

    auto it = std::find_if(subagents.begin(), subagents.end(),
                           [&](const SubagentDetail& s) { return s.name == name; });
    if (it != subagents.end()) {
        auto& existing = *it;
        if (entry.has_value()) {
            apply_registry_entry(existing, *entry);
        }
        if (existing.is_active && !started) {
            if (existing.started_at.has_value()) {
                existing.worked_duration +=
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - *existing.started_at);
                existing.started_at = std::nullopt;
            }
        } else if (!existing.is_active && started) {
            existing.started_at = now;
        }
        existing.is_active = started;
        if (!started) {
            existing.queue = std::nullopt;
            existing.paused = false;
        }
        existing.last_activity_at = now;
        if (active_tokens > 0) {
            existing.context_tokens = active_tokens;
        }
        if (started) {
            existing.task_id = ev.task;
        }
        existing.logs.push_back(std::move(log_entry));
    } else {
        SubagentDetail row;
        row.name = name;
        row.task_id = ev.task;
        row.started_at = started ? std::optional<decltype(now)>(now) : std::nullopt;
        row.worked_duration = std::chrono::milliseconds(0);
        row.last_activity_at = now;
        row.logs.push_back(std::move(log_entry));
        row.is_active = started;
        row.context_tokens = active_tokens;
        row.queue = std::nullopt;
        row.paused = false;
        if (entry.has_value()) {
            apply_registry_entry(row, *entry);
        }
        subagents.push_back(std::move(row));
    }
}

void update_subagent_queue(std::vector<SubagentDetail>& subagents,
                           agents::Agent agent,
                           std::optional<std::string_view> task,
                           std::optional<QueueState> queue) {
    auto [derived, _] = subagent_row_name(agent, task);
    auto entry = registry_entry_for_event(agent, task);
    std::string key = derived;
    if (entry.has_value()) {
        bool found = std::any_of(subagents.begin(), subagents.end(),
                                 [&](const SubagentDetail& r) { return r.name == entry->key; });
        if (found) key = entry->key;
    }
    auto it = std::find_if(subagents.begin(), subagents.end(),
                           [&](const SubagentDetail& s) { return s.name == key; });
    if (it == subagents.end()) {
        std::string slot = queue.has_value()
                               ? ("queued " + std::to_string(queue->position) + "/" +
                                  std::to_string(queue->of))
                               : "leaving the queue";
        async::log_debug("marmel::ui::helpers",
                         "queue transition for " + key + " (" + slot +
                             ") has no panel row yet and is dropped");
        return;
    }
    it->queue = queue;
    it->last_activity_at = std::chrono::steady_clock::now();
}

std::string subagent_row_key_for_tag(const std::vector<SubagentDetail>& rows,
                                     std::string_view tag) {
    for (const auto& s : rows) {
        if (s.name == tag) return tag.empty() ? std::string{} : std::string(tag);
    }
    auto is_w_run = [](std::string_view rest) -> bool {
        if (!rest.starts_with("-w")) return false;
        std::string_view digits = rest.substr(2);
        if (digits.empty()) return false;
        return std::all_of(digits.begin(), digits.end(),
                           [](unsigned char c) { return c >= '0' && c <= '9'; });
    };
    for (const auto& s : rows) {
        if (auto pos = s.name.find('#'); pos != std::string::npos) {
            std::string_view head(s.name.data(), pos);
            std::string_view handle(s.name.data() + pos + 1, s.name.size() - pos - 1);
            if (head == tag && !handle.empty()) {
                return s.name;
            }
        }
    }
    for (const auto& s : rows) {
        if (s.name.starts_with(tag)) {
            std::string_view rest(s.name.data() + tag.size(), s.name.size() - tag.size());
            if (is_w_run(rest)) {
                return s.name;
            }
        }
    }
    for (const auto& s : rows) {
        std::string clean;
        if (s.task_id.has_value()) {
            clean = std::string(task_id::normalize_task_id_ref(*s.task_id));
        }
        if (!clean.empty() && (tag == clean ||
                               (tag.size() > clean.size() + 1 && tag.ends_with("-" + clean)))) {
            return s.name;
        }
    }
    return std::string(tag);
}

void update_subagent_paused(std::vector<SubagentDetail>& subagents,
                            std::string_view agent_tag,
                            bool paused) {
    std::string key = subagent_row_key_for_tag(subagents, agent_tag);
    auto it = std::find_if(subagents.begin(), subagents.end(),
                           [&](const SubagentDetail& s) { return s.name == key; });
    if (it == subagents.end()) {
        async::log_debug("marmel::ui::helpers",
                         "stream-pause transition for " + key +
                             " has no panel row yet and is dropped");
        return;
    }
    if (it->paused == paused) return;
    it->paused = paused;
    it->last_activity_at = std::chrono::steady_clock::now();
}

void drain_delegation_events_with_transcript(
    Renderer& renderer,
    std::vector<SubagentDetail>& subagents,
    UiTranscript* transcript) {
    auto sink = orchestrator::get_delegation_event_sink();
    if (!sink) return;
    std::vector<orchestrator::DelegationEvent> events;
    {
        std::lock_guard<std::mutex> lock(sink->mu);
        events = std::move(sink->events);
        sink->events.clear();
    }
    bool changed = false;
    for (const auto& ev : events) {
        switch (ev.kind) {
            case orchestrator::DelegationEventKind::Started:
                update_subagent_lifecycle(subagents, ev);
                changed = true;
                break;
            case orchestrator::DelegationEventKind::Queued:
                update_subagent_queue(subagents, ev.agent,
                                      ev.task.has_value()
                                          ? std::optional<std::string_view>(*ev.task)
                                          : std::nullopt,
                                      QueueState{ev.position, ev.of});
                changed = true;
                break;
            case orchestrator::DelegationEventKind::Running:
                update_subagent_queue(subagents, ev.agent,
                                      ev.task.has_value()
                                          ? std::optional<std::string_view>(*ev.task)
                                          : std::nullopt,
                                      std::nullopt);
                changed = true;
                break;
            case orchestrator::DelegationEventKind::Completed: {
                update_subagent_lifecycle(subagents, ev);
                changed = true;
                if (transcript) {
                    std::string task_id_str = ev.task.value_or(std::string(agents::agent_as_str(ev.agent)));
                    transcript->append(UiRecord::task_completed(std::move(task_id_str)));
                }
                break;
            }
            case orchestrator::DelegationEventKind::Failed: {
                update_subagent_lifecycle(subagents, ev);
                changed = true;
                if (transcript) {
                    std::string task_id_str = ev.task.value_or(std::string(agents::agent_as_str(ev.agent)));
                    transcript->append(UiRecord::task_failed(std::move(task_id_str), ev.reason));
                }
                break;
            }
        }
        renderer.on_event(Event::make_delegation(ev));
    }
    if (changed) {
        renderer.set_subagents(subagents);
    }
}

std::string clean_task_id_string(std::string_view tid) {
    return std::string(task_id::normalize_task_id_ref(tid));
}

SubagentDetail* find_subagent_mut(std::vector<SubagentDetail>& subagents,
                                  std::string_view key_or_tag) {
    std::string clean = clean_task_id_string(key_or_tag);
    for (auto& s : subagents) {
        if (s.name == key_or_tag) return &s;
        if (s.task_id.has_value()) {
            std::string a_clean = clean_task_id_string(*s.task_id);
            if (!a_clean.empty() && a_clean == clean) return &s;
            if (!a_clean.empty() && s.name.ends_with(a_clean)) return &s;
        }
        if (!clean.empty() && s.name.ends_with(clean)) return &s;
    }
    return nullptr;
}

std::string extract_failure_reason(std::string_view text) {
    std::string_view trimmed = text_util::trim(text);
    if (trimmed.empty()) {
        return "unknown failure";
    }

    // Helper to get first non-empty line from a string_view
    auto first_non_empty_line = [](std::string_view s) -> std::string_view {
        while (!s.empty()) {
            auto nl = s.find('\n');
            std::string_view line = (nl == std::string_view::npos) ? s : s.substr(0, nl);
            if (!text_util::trim(line).empty()) {
                return line;
            }
            if (nl == std::string_view::npos) break;
            s = s.substr(nl + 1);
        }
        return {};
    };

    // 1. VALIDATOR REJECTION: <critique>
    if (auto pos = trimmed.find("VALIDATOR REJECTION:"); pos != std::string_view::npos) {
        std::string_view after = trimmed.substr(pos + std::string_view("VALIDATOR REJECTION:").size());
        std::string_view first_line = first_non_empty_line(after);
        std::string_view clean = text_util::trim(first_line);
        while (clean.ends_with('.')) {
            clean.remove_suffix(1);
        }
        clean = text_util::trim(clean);
        if (!clean.empty() && clean != "---------------") {
            return truncate_reason(clean, 120);
        }
    }

    // 2. Marker-shaped verdicts
    if (auto reason_opt = markers::failure_reason(trimmed); reason_opt.has_value()) {
        return truncate_reason(*reason_opt, 120);
    }

    // 3. ERROR: <reason>
    if (auto pos = trimmed.find("ERROR:"); pos != std::string_view::npos) {
        std::string_view after = trimmed.substr(pos + std::string_view("ERROR:").size());
        std::string_view first_line = first_non_empty_line(after);
        std::string_view clean = text_util::trim(first_line);
        if (!clean.empty()) {
            return truncate_reason(clean, 120);
        }
    }

    // 4. Lines starting with "Task aborted"
    {
        std::string_view rest = trimmed;
        while (!rest.empty()) {
            auto nl = rest.find('\n');
            std::string_view line = (nl == std::string_view::npos) ? rest : rest.substr(0, nl);
            std::string_view l = text_util::trim(line);
            std::string lower = text_util::to_ascii_lower(l);
            if (lower.starts_with("task aborted")) {
                return truncate_reason(l, 120);
            }
            if (nl == std::string_view::npos) break;
            rest = rest.substr(nl + 1);
        }
    }

    // 5. Fallback: first non-empty line
    std::string_view first_line = first_non_empty_line(trimmed);
    if (first_line.empty()) first_line = trimmed;
    std::string_view clean = text_util::trim(first_line);
    auto is_trim_char = [](char c) { return c == '*' || c == '`' || c == '#'; };
    while (!clean.empty() && is_trim_char(clean.front())) clean.remove_prefix(1);
    while (!clean.empty() && is_trim_char(clean.back())) clean.remove_suffix(1);
    clean = text_util::trim(clean);
    return truncate_reason(clean, 120);
}

} // namespace marmel::ui

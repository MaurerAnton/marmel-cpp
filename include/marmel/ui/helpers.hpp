// SPDX-License-Identifier: AGPL-3.0-only
// UI helper utilities: UTF-8 chunking, active subtasks & plan summaries,
// abort/reset command classifiers, error categorization, and registry-to-UI row projection.
// Rust origin: src/ui/helpers.rs.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/config.hpp"
#include "marmel/json.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/ui/events.hpp"
#include "marmel/ui/renderer.hpp"
#include "marmel/ui/transcript.hpp"

namespace marmel::ui {

std::string format_active_subtasks(const std::vector<SubagentDetail>& subagents);
std::string format_plan_progress_summary(std::string_view plan_content);

std::pair<std::string, std::optional<std::string>> load_system_prompt_with_plan_and_warning(
    const config::Config& cfg, const manager::Plan& plan);

std::string format_tool_call_display(std::string_view name, const Json& args_val);
std::vector<std::string_view> chunk_utf8(std::string_view s, std::size_t max_bytes);

bool submission_is_single_line(std::string_view line) noexcept;
bool is_abort_command(std::string_view line) noexcept;
bool is_bare_abort_word(std::string_view line) noexcept;
bool is_legacy_abort_command(std::string_view line) noexcept;
bool is_abort_for_renderer(const Renderer& renderer, std::string_view line) noexcept;
bool is_reset_command(std::string_view line) noexcept;

void handle_reset_command(Renderer& renderer,
                          manager::ContextEngine& ctx,
                          const config::Config& cfg,
                          const manager::Plan& plan,
                          std::vector<SubagentDetail>& subagents,
                          UiTranscript& transcript);

std::string_view classify_llm_error(std::string_view err_msg) noexcept;

std::optional<orchestrator::WorkerEntry> registry_entry_for_event(
    agents::Agent agent, std::optional<std::string_view> task);

bool project_subagent_rows(std::vector<SubagentDetail>& subagents);
std::string subagent_row_badge(const SubagentDetail& row);
std::optional<SubagentDetail> subagent_row_for_registry_key(std::string_view key);

void update_subagent_lifecycle(std::vector<SubagentDetail>& subagents,
                               const orchestrator::DelegationEvent& ev);
void update_subagent_queue(std::vector<SubagentDetail>& subagents,
                           agents::Agent agent,
                           std::optional<std::string_view> task,
                           std::optional<QueueState> queue);
std::string subagent_row_key_for_tag(const std::vector<SubagentDetail>& rows,
                                     std::string_view tag);
void update_subagent_paused(std::vector<SubagentDetail>& subagents,
                            std::string_view agent_tag,
                            bool paused);

void drain_delegation_events_with_transcript(
    Renderer& renderer,
    std::vector<SubagentDetail>& subagents,
    UiTranscript* transcript = nullptr);

std::string clean_task_id_string(std::string_view tid);
SubagentDetail* find_subagent_mut(std::vector<SubagentDetail>& subagents,
                                  std::string_view key_or_tag);
std::string extract_failure_reason(std::string_view text);

} // namespace marmel::ui

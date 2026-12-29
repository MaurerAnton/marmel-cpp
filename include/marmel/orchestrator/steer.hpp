// SPDX-License-Identifier: AGPL-3.0-only
// Steer Arbitrator, streaming response extractor, subtask action normalization,
// and plan summary helper.
// Rust origin: src/orchestrator/steer.rs + steer_extractor.rs + plan_summary.rs.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/harness/common.hpp"
#include "marmel/json.hpp"
#include "marmel/llm/client.hpp"
#include "marmel/manager/phase.hpp"

namespace marmel::orchestrator::steer {

inline constexpr std::uint64_t STEER_CALL_TIMEOUT_SECS = 180;

enum class SteerSubtaskAction {
    ForwardNotice,
    Cancel,
    DelegateTask,
    Sleep,
};

std::optional<SteerSubtaskAction> normalize_steer_subtask_action(std::string_view raw);
std::string_view steer_subtask_action_str(SteerSubtaskAction action) noexcept;

struct SteerSubtaskDecision {
    std::string tool_call_id;
    std::string action;
    std::optional<std::string> message;
    std::optional<std::string> agent_name;
    std::optional<std::string> prompt;
    std::optional<std::uint64_t> sleep_seconds;
    std::optional<bool> share_with_orchestrator;

    Json to_json() const;
    static SteerSubtaskDecision from_json(const Json& j);
};

struct SteerDecision {
    std::string decision;
    std::optional<std::string> response;
    std::optional<std::string> tier;
    std::optional<std::string> model;
    std::vector<SteerSubtaskDecision> subtasks;
    std::optional<std::uint64_t> sleep_seconds;
    std::optional<bool> share_with_orchestrator;
    std::optional<std::string> orchestrator_note;

    Json to_json() const;
    static std::optional<SteerDecision> parse(std::string_view raw);
};

enum class SteerOutcomeKind {
    Decided,
    QueueInstruction,
    SteerImmediately,
};

struct SteerOutcome {
    SteerOutcomeKind kind = SteerOutcomeKind::SteerImmediately;
    std::optional<SteerDecision> decision;
};

struct SteerContext {
    std::string main_goal;
    std::string orchestrator_status;
    std::string pending_approval;
    std::string plan_progress;
    std::string plan_content;
    std::string available_agents;
    std::string steering_history;
    std::string user_message;
    std::string active_subtasks;
};

/// Incremental JSON `"response"` string extractor for streaming Steer Arbitrator replies.
class StreamingResponseExtractor {
public:
    std::string feed(std::string_view chunk);
    void reset();
    bool started() const noexcept { return in_value_; }
    bool finished() const noexcept { return done_; }

private:
    std::string buf_;
    bool in_value_ = false;
    bool escape_ = false;
    bool done_ = false;
    std::size_t scan_pos_ = 0;
};

SteerDecision sleep_steer_decision(std::string_view arguments_json);
bool entry_names_notice_id(std::string_view text, std::string_view notice_id);
bool steering_entry_is_pending(std::string_view text);
bool same_steering_inquiry(std::string_view a, std::string_view b);

SteerOutcome arbitrate_steer_context_stream(
    const llm::ChatClient& client,
    const SteerContext& ctx,
    bool has_active_subtasks,
    const std::function<void(std::string_view)>& on_response_chunk,
    const std::shared_ptr<harness::HarnessStats>& stats = nullptr,
    const async::CancelToken* cancel = nullptr);

SteerOutcome arbitrate_steer(const llm::ChatClient& client,
                             const SteerContext& ctx,
                             bool has_active_subtasks,
                             const std::shared_ptr<harness::HarnessStats>& stats = nullptr,
                             const async::CancelToken* cancel = nullptr);

/// Compact execution plan summary used by SteerContext and UI status views.
std::string summarize_plan(const manager::Plan& plan);
std::string summarize_plan_markdown(std::string_view markdown);

} // namespace marmel::orchestrator::steer

namespace marmel::orchestrator {
using steer::SteerContext;
using steer::SteerDecision;
using steer::SteerOutcome;
using steer::SteerOutcomeKind;
using steer::SteerSubtaskAction;
using steer::SteerSubtaskDecision;
using steer::StreamingResponseExtractor;
using steer::arbitrate_steer;
using steer::arbitrate_steer_context_stream;
using steer::normalize_steer_subtask_action;
using steer::steering_entry_is_pending;
using steer::summarize_plan;
using steer::summarize_plan_markdown;
} // namespace marmel::orchestrator

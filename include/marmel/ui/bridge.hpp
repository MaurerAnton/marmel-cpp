// SPDX-License-Identifier: AGPL-3.0-only
// Bridge between LLM streaming turns, interactive renderer, and steer arbitration.
// Rust origin: src/ui/bridge/{mod,action,arbiter,drain,sink,steer}.rs.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/harness/common.hpp"
#include "marmel/llm/client.hpp"
#include "marmel/llm/stream.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/orchestrator/delegate.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/steer.hpp"
#include "marmel/ui/events.hpp"
#include "marmel/ui/renderer.hpp"
#include "marmel/ui/transcript.hpp"

namespace marmel::ui::bridge {

inline constexpr std::size_t MAX_ARBITRATION_ROUNDS = 5;
inline constexpr std::size_t MAX_CHAINED_SLEEP_EXTENSIONS = 3;
inline constexpr std::uint64_t MAX_CHAINED_SLEEP_SECONDS = 300;
inline constexpr std::uint64_t MAX_SINGLE_SLEEP_SECONDS = 300;

struct SharedSteeringHistory {
    mutable std::mutex mu;
    std::vector<std::pair<std::string, std::string>> entries;

    void push(std::string question, std::string response);
    std::vector<std::pair<std::string, std::string>> snapshot() const;
    void clear();
};

enum class SteerArbEventKind {
    Status,
    SteerResponse,
    SubtaskDelegation,
    QueueSteer,
    SteerTraceNote,
    ResetRequested,
    AbortRequested,
    Finished,
};

struct SteerArbEvent {
    SteerArbEventKind kind = SteerArbEventKind::Status;
    std::string text;
    std::optional<SteerTrace> trace;
    std::optional<orchestrator::SteerDecision> decision;
    std::vector<std::pair<std::string, std::string>> forwarded;
    bool abort_turn = false;
};

struct SteerArbChannel {
    std::mutex mu;
    std::queue<SteerArbEvent> events;
    bool closed = false;

    void push(SteerArbEvent ev);
    std::vector<SteerArbEvent> drain();
};

// Action routing helpers (ui/bridge/action.rs)
orchestrator::SteerSubtaskAction route_subtask(const orchestrator::SteerSubtaskDecision& subtask);
std::vector<std::string> addressed_worker_keys(std::optional<std::string_view> agent,
                                               std::optional<std::string_view> task);

enum class NoticeTargetingKind {
    SpecificWorkers,
    AllActive,
    Unroutable,
};

struct NoticeTargeting {
    NoticeTargetingKind kind = NoticeTargetingKind::Unroutable;
    std::vector<std::string> keys;
    std::string token;
};

NoticeTargeting notice_targets(const orchestrator::SteerSubtaskDecision& subtask);
std::string deliverable_verdict_line(std::string_view agent,
                                     std::optional<std::string_view> task_id,
                                     std::string_view summary);

// Sleep budget & chaining (ui/bridge/arbiter.rs)
std::uint64_t clamped_sleep_secs(std::optional<std::uint64_t> requested) noexcept;

enum class SleepStop {
    None,
    MaxExtensions,
    MaxSeconds,
    Cancel,
};

struct SleepBudget {
    std::size_t extensions = 0;
    std::uint64_t total_secs = 0;
    SleepStop stop = SleepStop::None;

    bool can_extend(std::uint64_t next_secs) const noexcept;
    void record(std::uint64_t secs) noexcept;
};

struct SleepChain {
    SleepBudget budget;
    std::vector<std::string> notes;
    std::string durable_reason() const;
};

struct ForwardOutcome {
    bool forwarded = false;
    std::string target;
    std::string notice_id;
    std::vector<std::string> evicted_ids;
};

std::vector<ForwardOutcome> post_forward_notices(
    const std::vector<orchestrator::SteerSubtaskDecision>& subtasks,
    std::string_view user_inquiry);

std::string forwarded_status(const std::vector<std::pair<std::string, std::string>>& forwarded,
                             bool resuming);
std::string unroutable_target_text(std::string_view token);
std::string wake_up_notice(std::string_view user_msg);

/// Stream sink forwarding LLM streaming tokens & tool calls into Renderer,
/// polling user input mid-stream for abort/reset/live steering arbitration.
class RendererSink final : public llm::StreamSink {
public:
    RendererSink(Renderer* renderer,
                 const config::Config* cfg,
                 std::shared_ptr<llm::ChatClient> client,
                 std::shared_ptr<orchestrator::OrchestratorManager> orchestrator_mgr,
                 std::vector<SubagentDetail>* subagents,
                 std::vector<std::string>* steer_queue,
                 std::shared_ptr<SharedSteeringHistory> steering_history,
                 UiTranscript* transcript = nullptr,
                 std::shared_ptr<harness::HarnessStats> stats = nullptr);

    void emit(llm::StreamEvent event) override;
    bool is_aborted() override;
    llm::StreamControl poll_control() override;
    llm::PauseAction on_pause(std::string_view user_input) override;

    bool reset_requested() const noexcept { return reset_requested_; }
    bool steer_abort_requested() const noexcept { return steer_abort_requested_; }
    std::uint64_t requested_sleep_secs() const noexcept { return requested_sleep_secs_; }

    void set_main_goal(std::string goal) { main_goal_ = std::move(goal); }
    void flush_background_arbitrations();

private:
    Renderer* renderer_ = nullptr;
    [[maybe_unused]] const config::Config* cfg_ = nullptr;
    std::string main_goal_;
    std::shared_ptr<llm::ChatClient> client_;
    std::shared_ptr<orchestrator::OrchestratorManager> orchestrator_;
    std::vector<SubagentDetail>* subagents_ = nullptr;
    std::vector<std::string>* steer_queue_ = nullptr;
    std::shared_ptr<SharedSteeringHistory> steering_history_;
    UiTranscript* transcript_ = nullptr;
    std::shared_ptr<harness::HarnessStats> stats_;
    std::shared_ptr<SteerArbChannel> arb_channel_;
    std::vector<std::thread> arb_threads_;
    bool reset_requested_ = false;
    bool steer_abort_requested_ = false;
    std::uint64_t requested_sleep_secs_ = 0;
};

/// Spawn background steer arbitration thread communicating over `channel`.
std::thread spawn_steer_arbitration(
    std::string user_msg,
    const config::Config& cfg,
    std::shared_ptr<llm::ChatClient> client,
    std::shared_ptr<orchestrator::OrchestratorManager> orchestrator_mgr,
    std::shared_ptr<SharedSteeringHistory> steering_history,
    std::shared_ptr<SteerArbChannel> channel,
    std::shared_ptr<harness::HarnessStats> stats = nullptr,
    std::string main_goal = {});

struct DrainSteerOutcome {
    bool abort_turn = false;
    bool reset_requested = false;
};

DrainSteerOutcome drain_steer_arbitration_events_with_transcript(
    SteerArbChannel& channel,
    Renderer& renderer,
    std::vector<std::string>& steer_queue,
    UiTranscript* transcript = nullptr);

} // namespace marmel::ui::bridge

// SPDX-License-Identifier: AGPL-3.0-only
// Model slot preemption & conditional stream pause/resume for steering arbitration.
// Rust origin: src/orchestrator/preemption.rs.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/llm/stream.hpp"

namespace marmel::orchestrator::preemption {

struct StreamIdentity {
    std::string agent_tag;
    std::optional<std::string> agent_name;
    std::optional<std::string> task_id;
    std::optional<async::CancelToken> cancel_token;

    bool matches(std::optional<std::string_view> target_agent,
                 std::string_view target_tool_call_id) const;
};

bool models_conflict(std::string_view m1, std::string_view m2);

struct PausedStreamHandle;

/// RAII StreamSink for background specialists/validators that listens for
/// preemption requests and cooperative worker pauses.
class PreemptibleStreamSink : public llm::StreamSink {
public:
    static std::unique_ptr<PreemptibleStreamSink> register_stream(
        std::string agent_tag,
        std::string model);

    static std::unique_ptr<PreemptibleStreamSink> register_full(
        std::string agent_tag,
        std::optional<std::string> agent_name,
        std::optional<std::string> task_id,
        std::optional<async::CancelToken> cancel_token,
        std::string model);

    ~PreemptibleStreamSink() override;

    void emit(llm::StreamEvent event) override;
    bool is_aborted() override;
    llm::StreamControl poll_control() override;
    llm::PauseAction on_pause(std::string_view user_input) override;

    const StreamIdentity& identity() const noexcept { return identity_; }
    const std::string& model() const noexcept { return model_; }
    std::uint64_t id() const noexcept { return id_; }

    struct State;

private:
    std::uint64_t id_ = 0;
    StreamIdentity identity_;
    std::string model_;
    std::shared_ptr<State> state_;
};

/// RAII guard holding all specialist streams paused during one steering arbitration.
/// Dropping resumes any streams not explicitly aborted.
class PreemptionGuard {
public:
    PreemptionGuard() = default;
    ~PreemptionGuard();
    PreemptionGuard(PreemptionGuard&& other) noexcept;
    PreemptionGuard& operator=(PreemptionGuard&& other) noexcept;
    PreemptionGuard(const PreemptionGuard&) = delete;
    PreemptionGuard& operator=(const PreemptionGuard&) = delete;

    std::size_t paused_count() const noexcept;
    std::size_t running_count() const noexcept;
    void abort_all();
    void abort_matching(std::optional<std::string_view> target_agent,
                        std::string_view target_tool_call_id);
    void resume_all();

private:
    friend PreemptionGuard pause_conflicting_streams(std::string_view arbitrator_backend,
                                                     std::string_view arbitrator_model,
                                                     std::string_view user_input,
                                                     std::chrono::milliseconds wait_timeout);
    std::vector<std::shared_ptr<PausedStreamHandle>> handles_;
};

/// Conditionally pause active specialist streams sharing the arbitrator's model
/// unless the arbitrator's backend+model pool has spare session capacity.
/// Unacknowledged streams on ACK timeout are preserved running (never cancelled)
/// and remain addressable by `abort_all()` / `abort_matching()`.
PreemptionGuard pause_conflicting_streams(std::string_view arbitrator_backend,
                                          std::string_view arbitrator_model,
                                          std::string_view user_input,
                                          std::chrono::milliseconds wait_timeout = std::chrono::milliseconds(1500));

/// Upstream-compatible optional-backend entry point (unknown/empty backend treats capacity as saturated).
PreemptionGuard preempt_conflicting_stream_on_backend(
    std::optional<std::string_view> arbitrator_backend,
    std::string_view arbitrator_model,
    std::string_view user_input,
    std::chrono::milliseconds wait_timeout = std::chrono::milliseconds(1500));

std::size_t active_stream_count();

} // namespace marmel::orchestrator::preemption

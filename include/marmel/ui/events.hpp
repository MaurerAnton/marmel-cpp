// SPDX-License-Identifier: AGPL-3.0-only
// Shared UI event & delegation event types exchanged between Orchestrator,
// LLM streaming, Session, and TUI/Raw renderers.
// Rust origin: src/ui/mod.rs + src/orchestrator/delegation.rs.
#pragma once

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/agents/roles.hpp"

namespace marmel::orchestrator {

enum class DelegationEventKind {
    Started,
    Queued,
    Running,
    Completed,
    Failed,
};

struct DelegationEvent {
    DelegationEventKind kind = DelegationEventKind::Started;
    agents::Agent agent = agents::Agent::Coder;
    std::optional<std::string> task;
    std::size_t position = 0; // Queued only (1-based)
    std::size_t of = 0;       // Queued only (queue depth)
    std::optional<std::string> reason; // Failed only

    static DelegationEvent started(agents::Agent a, std::optional<std::string> t) {
        return {DelegationEventKind::Started, a, std::move(t), 0, 0, std::nullopt};
    }
    static DelegationEvent queued(agents::Agent a, std::optional<std::string> t, std::size_t pos, std::size_t depth) {
        return {DelegationEventKind::Queued, a, std::move(t), pos, depth, std::nullopt};
    }
    static DelegationEvent running(agents::Agent a, std::optional<std::string> t) {
        return {DelegationEventKind::Running, a, std::move(t), 0, 0, std::nullopt};
    }
    static DelegationEvent completed(agents::Agent a, std::optional<std::string> t) {
        return {DelegationEventKind::Completed, a, std::move(t), 0, 0, std::nullopt};
    }
    static DelegationEvent failed(agents::Agent a, std::optional<std::string> t, std::optional<std::string> r) {
        return {DelegationEventKind::Failed, a, std::move(t), 0, 0, std::move(r)};
    }
};

} // namespace marmel::orchestrator

namespace marmel::ui {

inline constexpr std::string_view MANAGER_TARGET = "manager";

struct QueueState {
    std::size_t position = 0;
    std::size_t of = 0;
    bool operator==(const QueueState& o) const = default;
};

struct SubagentDetail {
    std::string name;
    std::optional<std::string> task_id;
    std::string prompt;
    std::optional<std::chrono::steady_clock::time_point> started_at;
    std::chrono::milliseconds worked_duration{0};
    std::optional<std::chrono::steady_clock::time_point> last_activity_at;
    std::vector<std::string> logs;
    std::string thinking;
    std::string content;
    bool is_active = false;
    std::optional<QueueState> queue;
    bool paused = false;
    std::size_t context_tokens = 0;
    std::optional<std::string> status_label;
    std::size_t implementation_turns = 0;
    std::size_t validation_rounds = 0;
    std::optional<std::string> latest_validator_feedback;
};

enum class SteerStage {
    Queued,
    Delivered,
    Revoked,
};

inline constexpr std::string_view steer_stage_label(SteerStage s) noexcept {
    switch (s) {
        case SteerStage::Queued: return "queued";
        case SteerStage::Delivered: return "delivered";
        case SteerStage::Revoked: return "not delivered";
    }
    return "queued";
}

struct SteerTrace {
    SteerStage stage = SteerStage::Queued;
    std::string text;
    std::string target;
    std::optional<std::string> notice_id;
    std::string reason;

    static SteerTrace queued(std::string t, std::string tgt, std::string rsn) {
        return {SteerStage::Queued, std::move(t), std::move(tgt), std::nullopt, std::move(rsn)};
    }
    bool operator==(const SteerTrace& o) const = default;
};

enum class EventKind {
    Message,
    SteerResponse,
    Thinking,
    SubagentMessage,
    SubagentThinking,
    SubagentStreamPause,
    ToolCall,
    ToolResult,
    Status,
    Delegation,
    Done,
    TokensIn,
    TokensOut,
};

struct Event {
    EventKind kind = EventKind::Done;
    std::string text;
    std::string agent_tag;
    bool paused = false;
    std::size_t tokens = 0;
    std::optional<orchestrator::DelegationEvent> delegation;

    static Event message(std::string s) { Event e; e.kind = EventKind::Message; e.text = std::move(s); return e; }
    static Event steer_response(std::string s) { Event e; e.kind = EventKind::SteerResponse; e.text = std::move(s); return e; }
    static Event thinking(std::string s) { Event e; e.kind = EventKind::Thinking; e.text = std::move(s); return e; }
    static Event subagent_message(std::string tag, std::string s) {
        Event e; e.kind = EventKind::SubagentMessage; e.agent_tag = std::move(tag); e.text = std::move(s); return e;
    }
    static Event subagent_thinking(std::string tag, std::string s) {
        Event e; e.kind = EventKind::SubagentThinking; e.agent_tag = std::move(tag); e.text = std::move(s); return e;
    }
    static Event subagent_stream_pause(std::string tag, bool p) {
        Event e; e.kind = EventKind::SubagentStreamPause; e.agent_tag = std::move(tag); e.paused = p; return e;
    }
    static Event tool_call(std::string s) { Event e; e.kind = EventKind::ToolCall; e.text = std::move(s); return e; }
    static Event tool_result(std::string s) { Event e; e.kind = EventKind::ToolResult; e.text = std::move(s); return e; }
    static Event status(std::string s) { Event e; e.kind = EventKind::Status; e.text = std::move(s); return e; }
    static Event make_delegation(orchestrator::DelegationEvent d) {
        Event e; e.kind = EventKind::Delegation; e.delegation = std::move(d); return e;
    }
    static Event done() { Event e; e.kind = EventKind::Done; return e; }
    static Event tokens_in(std::size_t n) { Event e; e.kind = EventKind::TokensIn; e.tokens = n; return e; }
    static Event tokens_out(std::size_t n) { Event e; e.kind = EventKind::TokensOut; e.tokens = n; return e; }
};

} // namespace marmel::ui

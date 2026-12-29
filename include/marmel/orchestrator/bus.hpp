// SPDX-License-Identifier: AGPL-3.0-only
// Global session event bus, status channel, steering conversation history, and
// process-wide + thread-local worker cancellation tokens.
// Rust origin: src/orchestrator/bus.rs.
#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/ui/events.hpp"

namespace marmel::orchestrator {

using SharedSteeringHistory =
    std::shared_ptr<std::pair<std::shared_mutex, std::vector<std::pair<std::string, std::string>>>>;

struct SteeringHistoryStore {
    mutable std::shared_mutex mu;
    std::vector<std::pair<std::string, std::string>> entries;
};
using SteeringHistoryPtr = std::shared_ptr<SteeringHistoryStore>;

// Cancellation
async::CancelToken global_cancellation_token();
void cancel_all();
bool is_globally_cancelled();
bool is_current_or_global_cancelled();
void reset_cancellation();

/// Thread-local current worker cancellation token scope (mirroring tokio::task_local!).
std::optional<async::CancelToken> current_worker_token();

class ScopedWorkerToken {
public:
    explicit ScopedWorkerToken(async::CancelToken token);
    ~ScopedWorkerToken();
    ScopedWorkerToken(const ScopedWorkerToken&) = delete;
    ScopedWorkerToken& operator=(const ScopedWorkerToken&) = delete;

private:
    std::optional<async::CancelToken> prev_;
};

// Event & status sinks
void set_status_sender(std::shared_ptr<async::Channel<std::string>> tx);
void set_event_sender(std::shared_ptr<async::Channel<ui::Event>> tx);
void clear_senders();
void emit_status(std::string msg);
void emit_event(ui::Event ev);

// Delegation event sink (shared with OrchestratorManager)
using DelegationEventQueue = std::shared_ptr<std::pair<std::mutex, std::vector<DelegationEvent>>>;
struct DelegationSink {
    std::mutex mu;
    std::vector<DelegationEvent> events;
};
using DelegationSinkPtr = std::shared_ptr<DelegationSink>;

void set_delegation_event_sink(DelegationSinkPtr sink);
DelegationSinkPtr get_delegation_event_sink();
void push_delegation_event(DelegationEvent ev);

// Steering conversation history
void set_steering_history(SteeringHistoryPtr hist);
SteeringHistoryPtr get_steering_history();
void clear_steering_history();
void record_steering_exchange(std::optional<std::string_view> notice_id,
                              std::string_view user_inquiry,
                              std::string_view arbitrator_response);

} // namespace marmel::orchestrator

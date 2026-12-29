// SPDX-License-Identifier: AGPL-3.0-only
// Global session event bus, status channel, steering conversation history, and
// process-wide + thread-local worker cancellation tokens.
// Rust origin: src/orchestrator/bus.rs.

#include "marmel/orchestrator/bus.hpp"

#include <mutex>
#include <shared_mutex>
#include <utility>

#include "marmel/orchestrator/steer.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/text_util.hpp"

namespace marmel::orchestrator {

namespace {

std::shared_mutex& status_mutex() {
    static std::shared_mutex mu;
    return mu;
}

std::shared_ptr<async::Channel<std::string>>& status_sender_storage() {
    static std::shared_ptr<async::Channel<std::string>> tx;
    return tx;
}

std::shared_mutex& event_mutex() {
    static std::shared_mutex mu;
    return mu;
}

std::shared_ptr<async::Channel<ui::Event>>& event_sender_storage() {
    static std::shared_ptr<async::Channel<ui::Event>> tx;
    return tx;
}

std::shared_mutex& global_cancel_mutex() {
    static std::shared_mutex mu;
    return mu;
}

async::CancelToken& global_cancel_storage() {
    static async::CancelToken token;
    return token;
}

thread_local std::optional<async::CancelToken> tl_worker_token;

std::shared_mutex& delegation_sink_mutex() {
    static std::shared_mutex mu;
    return mu;
}

DelegationSinkPtr& delegation_sink_storage() {
    static DelegationSinkPtr sink;
    return sink;
}

std::shared_mutex& steering_history_mutex() {
    static std::shared_mutex mu;
    return mu;
}

SteeringHistoryPtr& steering_history_storage() {
    static SteeringHistoryPtr hist;
    return hist;
}

} // namespace

// ---------------------------------------------------------------------------
// Cancellation
// ---------------------------------------------------------------------------

async::CancelToken global_cancellation_token() {
    std::shared_lock<std::shared_mutex> lock(global_cancel_mutex());
    return global_cancel_storage();
}

void cancel_all() {
    {
        std::shared_lock<std::shared_mutex> lock(global_cancel_mutex());
        global_cancel_storage().cancel();
    }
    cancel_all_active_workers();
}

bool is_globally_cancelled() {
    std::shared_lock<std::shared_mutex> lock(global_cancel_mutex());
    return global_cancel_storage().is_cancelled();
}

bool is_current_or_global_cancelled() {
    if (is_globally_cancelled()) {
        return true;
    }
    if (tl_worker_token.has_value()) {
        return tl_worker_token->is_cancelled();
    }
    return false;
}

void reset_cancellation() {
    std::unique_lock<std::shared_mutex> lock(global_cancel_mutex());
    global_cancel_storage() = async::CancelToken();
}

std::optional<async::CancelToken> current_worker_token() {
    return tl_worker_token;
}

ScopedWorkerToken::ScopedWorkerToken(async::CancelToken token) {
    prev_ = tl_worker_token;
    tl_worker_token = std::move(token);
}

ScopedWorkerToken::~ScopedWorkerToken() {
    tl_worker_token = std::move(prev_);
}

// ---------------------------------------------------------------------------
// Event & status sinks
// ---------------------------------------------------------------------------

void set_status_sender(std::shared_ptr<async::Channel<std::string>> tx) {
    std::unique_lock<std::shared_mutex> lock(status_mutex());
    status_sender_storage() = std::move(tx);
}

void set_event_sender(std::shared_ptr<async::Channel<ui::Event>> tx) {
    std::unique_lock<std::shared_mutex> lock(event_mutex());
    event_sender_storage() = std::move(tx);
}

void clear_senders() {
    {
        std::unique_lock<std::shared_mutex> lock(status_mutex());
        status_sender_storage().reset();
    }
    {
        std::unique_lock<std::shared_mutex> lock(event_mutex());
        event_sender_storage().reset();
    }
}

void emit_status(std::string msg) {
    std::shared_ptr<async::Channel<std::string>> tx;
    {
        std::shared_lock<std::shared_mutex> lock(status_mutex());
        tx = status_sender_storage();
    }
    if (tx) {
        (void)tx->send(std::move(msg));
    }
}

void emit_event(ui::Event ev) {
    std::shared_ptr<async::Channel<ui::Event>> tx;
    {
        std::shared_lock<std::shared_mutex> lock(event_mutex());
        tx = event_sender_storage();
    }
    if (tx) {
        (void)tx->send(std::move(ev));
    }
}

// ---------------------------------------------------------------------------
// Delegation event sink
// ---------------------------------------------------------------------------

void set_delegation_event_sink(DelegationSinkPtr sink) {
    std::unique_lock<std::shared_mutex> lock(delegation_sink_mutex());
    delegation_sink_storage() = std::move(sink);
}

DelegationSinkPtr get_delegation_event_sink() {
    std::shared_lock<std::shared_mutex> lock(delegation_sink_mutex());
    return delegation_sink_storage();
}

void push_delegation_event(DelegationEvent ev) {
    auto sink = get_delegation_event_sink();
    if (sink) {
        std::lock_guard<std::mutex> lock(sink->mu);
        sink->events.push_back(ev);
    }
    emit_event(ui::Event::make_delegation(std::move(ev)));
}

// ---------------------------------------------------------------------------
// Steering conversation history
// ---------------------------------------------------------------------------

void set_steering_history(SteeringHistoryPtr hist) {
    std::unique_lock<std::shared_mutex> lock(steering_history_mutex());
    steering_history_storage() = std::move(hist);
}

SteeringHistoryPtr get_steering_history() {
    std::shared_lock<std::shared_mutex> lock(steering_history_mutex());
    return steering_history_storage();
}

void clear_steering_history() {
    std::unique_lock<std::shared_mutex> lock(steering_history_mutex());
    steering_history_storage().reset();
}

void record_steering_exchange(std::optional<std::string_view> notice_id,
                              std::string_view user_inquiry,
                              std::string_view arbitrator_response) {
    auto hist_ptr = get_steering_history();
    if (!hist_ptr) {
        return;
    }

    std::unique_lock<std::shared_mutex> lock(hist_ptr->mu);
    bool matched = false;

    // 1. Exact notice-id key: the entry must name this id as a whole token.
    if (notice_id.has_value()) {
        std::string_view nid = text_util::trim(*notice_id);
        if (!nid.empty()) {
            for (auto it = hist_ptr->entries.rbegin(); it != hist_ptr->entries.rend(); ++it) {
                if (steer::entry_names_notice_id(it->second, nid) &&
                    steer::steering_entry_is_pending(it->second)) {
                    it->second = std::string(arbitrator_response);
                    matched = true;
                    break;
                }
            }
        }
    }

    // 2. Exact inquiry key: whole-string equality after trim + ASCII case-fold.
    if (!matched) {
        for (auto it = hist_ptr->entries.rbegin(); it != hist_ptr->entries.rend(); ++it) {
            if (steer::same_steering_inquiry(user_inquiry, it->first) &&
                steer::steering_entry_is_pending(it->second)) {
                it->second = std::string(arbitrator_response);
                matched = true;
                break;
            }
        }
    }

    // 3. No recorded pending entry is addressed: append as its own entry.
    if (!matched) {
        hist_ptr->entries.emplace_back(std::string(user_inquiry), std::string(arbitrator_response));
    }
}

} // namespace marmel::orchestrator

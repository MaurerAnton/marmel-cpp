// SPDX-License-Identifier: AGPL-3.0-only
// Model slot preemption & conditional stream pause/resume for steering arbitration.
// Rust origin: src/orchestrator/preemption.rs.

#include "marmel/orchestrator/preemption.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/pool.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/ui/events.hpp"

namespace marmel::orchestrator::preemption {

struct PausedStreamHandle {
    StreamIdentity identity;
    std::string user_input;
    bool was_paused = false;

    mutable std::mutex mu;
    std::condition_variable cv;
    bool acknowledged = false;
    bool decided = false;
    bool stale = false;
    llm::PauseAction action = llm::PauseAction::Resume;
};

struct PreemptibleStreamSink::State {
    StreamIdentity identity;
    std::string model;

    std::mutex mu;
    std::queue<std::shared_ptr<PausedStreamHandle>> pause_requests;
    std::shared_ptr<PausedStreamHandle> pending_handle;
    std::optional<std::string> manual_pause_key;
    bool closed = false;
};

namespace {

std::atomic<std::uint64_t> g_next_stream_id{1};
std::shared_mutex g_streams_mu;
std::map<std::uint64_t, std::shared_ptr<PreemptibleStreamSink::State>> g_active_streams;

notice::WorkerRoutingIdentity routing_identity_for(const StreamIdentity& id) {
    auto ident = notice::worker_routing_identity(id.agent_tag);
    if (id.agent_name.has_value()) {
        std::string_view trimmed = text_util::trim(*id.agent_name);
        if (!trimmed.empty()) {
            ident.agent_name = text_util::to_ascii_lower(trimmed);
        }
    }
    if (id.task_id.has_value()) {
        std::string_view clean = task_id::normalize_task_id_ref(*id.task_id);
        if (!clean.empty()) {
            ident.task_id = text_util::to_ascii_lower(clean);
        }
    }
    return ident;
}

} // namespace

bool StreamIdentity::matches(std::optional<std::string_view> target_agent,
                             std::string_view target_tool_call_id) const {
    const auto ident = routing_identity_for(*this);
    const std::string clean_tid =
        text_util::to_ascii_lower(task_id::normalize_task_id_ref(target_tool_call_id));
    const std::string clean_agent =
        target_agent.has_value()
            ? text_util::to_ascii_lower(task_id::normalize_task_id_ref(*target_agent))
            : std::string{};

    if (clean_tid.empty() && clean_agent.empty()) {
        return false;
    }
    if (!clean_tid.empty() && ident.routes(clean_tid)) {
        return true;
    }
    if (!clean_agent.empty() && ident.routes(clean_agent)) {
        return true;
    }
    return false;
}

bool models_conflict(std::string_view m1, std::string_view m2) {
    std::string_view t1 = text_util::trim(m1);
    std::string_view t2 = text_util::trim(m2);
    if (t1.empty() || t2.empty()) {
        return true;
    }
    return text_util::eq_ignore_ascii_case(t1, t2);
}

std::unique_ptr<PreemptibleStreamSink> PreemptibleStreamSink::register_stream(
    std::string agent_tag,
    std::string model) {
    return register_full(std::move(agent_tag), std::nullopt, std::nullopt, std::nullopt, std::move(model));
}

std::unique_ptr<PreemptibleStreamSink> PreemptibleStreamSink::register_full(
    std::string agent_tag,
    std::optional<std::string> agent_name,
    std::optional<std::string> task_id,
    std::optional<async::CancelToken> cancel_token,
    std::string model) {
    const std::uint64_t id = g_next_stream_id.fetch_add(1, std::memory_order_relaxed);

    if (!agent_name.has_value()) {
        auto dash = agent_tag.find('-');
        agent_name = (dash == std::string::npos) ? agent_tag : agent_tag.substr(0, dash);
    }
    if (!task_id.has_value()) {
        auto rdash = agent_tag.rfind('-');
        if (rdash != std::string::npos && rdash + 1 < agent_tag.size()) {
            task_id = agent_tag.substr(rdash + 1);
        }
    }

    StreamIdentity identity;
    identity.agent_tag = std::move(agent_tag);
    identity.agent_name = std::move(agent_name);
    identity.task_id = std::move(task_id);
    identity.cancel_token = std::move(cancel_token);

    auto st = std::make_shared<State>();
    st->identity = identity;
    st->model = model;

    {
        std::unique_lock<std::shared_mutex> lk(g_streams_mu);
        g_active_streams.emplace(id, st);
    }

    auto sink = std::unique_ptr<PreemptibleStreamSink>(new PreemptibleStreamSink());
    sink->id_ = id;
    sink->identity_ = std::move(identity);
    sink->model_ = std::move(model);
    sink->state_ = std::move(st);
    return sink;
}

PreemptibleStreamSink::~PreemptibleStreamSink() {
    {
        std::unique_lock<std::shared_mutex> lk(g_streams_mu);
        g_active_streams.erase(id_);
    }
    if (state_) {
        std::vector<std::shared_ptr<PausedStreamHandle>> leftover;
        {
            std::lock_guard<std::mutex> lk(state_->mu);
            state_->closed = true;
            while (!state_->pause_requests.empty()) {
                leftover.push_back(std::move(state_->pause_requests.front()));
                state_->pause_requests.pop();
            }
            if (state_->pending_handle) {
                leftover.push_back(std::move(state_->pending_handle));
            }
        }
        for (const auto& h : leftover) {
            std::lock_guard<std::mutex> hlk(h->mu);
            h->stale = true;
            h->cv.notify_all();
        }
    }
}

void PreemptibleStreamSink::emit(llm::StreamEvent event) {
    switch (event.kind) {
        case llm::StreamEventKind::Content:
            emit_event(ui::Event::subagent_message(identity_.agent_tag, std::move(event.text)));
            break;
        case llm::StreamEventKind::Thinking:
            emit_event(ui::Event::subagent_thinking(identity_.agent_tag, std::move(event.text)));
            break;
        case llm::StreamEventKind::Status:
            emit_status(std::move(event.text));
            break;
    }
}

bool PreemptibleStreamSink::is_aborted() {
    if (is_globally_cancelled()) {
        return true;
    }
    if (identity_.cancel_token.has_value() && identity_.cancel_token->is_cancelled()) {
        return true;
    }
    return false;
}

llm::StreamControl PreemptibleStreamSink::poll_control() {
    if (identity_.cancel_token.has_value()) {
        if (auto key = worker_pause::paused_key_for_token(*identity_.cancel_token); key.has_value()) {
            std::lock_guard<std::mutex> lk(state_->mu);
            state_->manual_pause_key = std::move(key);
            return llm::StreamControl::pause("Subagent pause requested");
        }
    }

    if (!state_) {
        return llm::StreamControl::cont();
    }

    std::lock_guard<std::mutex> lk(state_->mu);
    while (!state_->pause_requests.empty()) {
        auto handle = std::move(state_->pause_requests.front());
        state_->pause_requests.pop();
        if (!handle) {
            continue;
        }
        bool is_stale = false;
        std::string input;
        {
            std::lock_guard<std::mutex> hlk(handle->mu);
            is_stale = handle->stale || handle->decided;
            input = handle->user_input;
        }
        if (is_stale) {
            async::log_debug("preemption",
                             "Discarding stale preemption signal for " + identity_.agent_tag);
            continue;
        }
        state_->pending_handle = std::move(handle);
        return llm::StreamControl::pause(std::move(input));
    }

    return llm::StreamControl::cont();
}

llm::PauseAction PreemptibleStreamSink::on_pause(std::string_view /*user_input*/) {
    if (!state_) {
        return llm::PauseAction::Resume;
    }

    std::optional<std::string> manual_key;
    std::shared_ptr<PausedStreamHandle> handle;
    {
        std::lock_guard<std::mutex> lk(state_->mu);
        manual_key = std::exchange(state_->manual_pause_key, std::nullopt);
        if (!manual_key.has_value()) {
            handle = std::exchange(state_->pending_handle, nullptr);
        }
    }

    if (manual_key.has_value() && identity_.cancel_token.has_value()) {
        return worker_pause::wait(*manual_key, *identity_.cancel_token)
                   ? llm::PauseAction::Resume
                   : llm::PauseAction::Abort;
    }

    if (!handle) {
        return llm::PauseAction::Resume;
    }

    emit_status("[" + identity_.agent_tag + "] Yielded model slot (" + model_ +
                ") to Steer Arbitrator — stream paused");
    emit_event(ui::Event::subagent_stream_pause(identity_.agent_tag, true));

    llm::PauseAction decided_action = llm::PauseAction::Resume;
    {
        std::unique_lock<std::mutex> hlk(handle->mu);
        if (handle->stale) {
            emit_event(ui::Event::subagent_stream_pause(identity_.agent_tag, false));
            return llm::PauseAction::Resume;
        }
        handle->acknowledged = true;
        handle->cv.notify_all();

        while (!handle->decided && !handle->stale) {
            if (is_aborted()) {
                decided_action = llm::PauseAction::Abort;
                break;
            }
            handle->cv.wait_for(hlk, std::chrono::milliseconds(25));
        }
        if (handle->decided) {
            decided_action = handle->action;
        }
    }

    if (decided_action == llm::PauseAction::Resume) {
        emit_status("[" + identity_.agent_tag + "] Model slot reclaimed — resuming stream...");
    }
    emit_event(ui::Event::subagent_stream_pause(identity_.agent_tag, false));
    return decided_action;
}

PreemptionGuard::~PreemptionGuard() {
    resume_all();
}

PreemptionGuard::PreemptionGuard(PreemptionGuard&& other) noexcept
    : handles_(std::move(other.handles_)) {
    other.handles_.clear();
}

PreemptionGuard& PreemptionGuard::operator=(PreemptionGuard&& other) noexcept {
    if (this != &other) {
        resume_all();
        handles_ = std::move(other.handles_);
        other.handles_.clear();
    }
    return *this;
}

std::size_t PreemptionGuard::paused_count() const noexcept {
    std::size_t count = 0;
    for (const auto& h : handles_) {
        if (!h || !h->was_paused) {
            continue;
        }
        std::lock_guard<std::mutex> lk(h->mu);
        if (h->acknowledged && !h->stale) {
            ++count;
        }
    }
    return count;
}

std::size_t PreemptionGuard::running_count() const noexcept {
    std::size_t count = 0;
    for (const auto& h : handles_) {
        if (!h) {
            continue;
        }
        std::lock_guard<std::mutex> lk(h->mu);
        if (!h->was_paused || !h->acknowledged || h->stale) {
            ++count;
        }
    }
    return count;
}

void PreemptionGuard::abort_all() {
    for (const auto& h : handles_) {
        if (!h) {
            continue;
        }
        if (h->identity.cancel_token.has_value()) {
            h->identity.cancel_token->cancel();
        }
        std::lock_guard<std::mutex> lk(h->mu);
        if (!h->decided) {
            h->action = llm::PauseAction::Abort;
            h->decided = true;
            h->cv.notify_all();
        }
    }
}

void PreemptionGuard::abort_matching(std::optional<std::string_view> target_agent,
                                     std::string_view target_tool_call_id) {
    for (const auto& h : handles_) {
        if (!h) {
            continue;
        }
        if (!h->identity.matches(target_agent, target_tool_call_id)) {
            continue;
        }
        if (h->identity.cancel_token.has_value()) {
            h->identity.cancel_token->cancel();
        }
        std::lock_guard<std::mutex> lk(h->mu);
        if (!h->decided) {
            h->action = llm::PauseAction::Abort;
            h->decided = true;
            h->cv.notify_all();
        }
    }
}

void PreemptionGuard::resume_all() {
    for (const auto& h : handles_) {
        if (!h) {
            continue;
        }
        std::lock_guard<std::mutex> lk(h->mu);
        if (!h->decided) {
            h->action = llm::PauseAction::Resume;
            h->decided = true;
            h->cv.notify_all();
        }
    }
    handles_.clear();
}

PreemptionGuard pause_conflicting_streams(std::string_view arbitrator_backend,
                                          std::string_view arbitrator_model,
                                          std::string_view user_input,
                                          std::chrono::milliseconds wait_timeout) {
    PreemptionGuard guard;

    std::vector<std::shared_ptr<PreemptibleStreamSink::State>> matching;
    {
        std::shared_lock<std::shared_mutex> lk(g_streams_mu);
        for (const auto& [_, st] : g_active_streams) {
            if (st && models_conflict(st->model, arbitrator_model)) {
                matching.push_back(st);
            }
        }
    }
    if (matching.empty()) {
        return guard;
    }

    const bool spare_capacity =
        !text_util::trim(arbitrator_backend).empty() &&
        pool::has_spare_session_capacity(arbitrator_backend, arbitrator_model);

    if (spare_capacity) {
        // Spare session capacity: leave streams running without pausing, but track identities
        // so abort_matching / abort_all still cancels them cleanly.
        guard.handles_.reserve(matching.size());
        for (const auto& st : matching) {
            auto h = std::make_shared<PausedStreamHandle>();
            h->identity = st->identity;
            h->user_input = std::string(user_input);
            h->was_paused = false;
            h->decided = true;
            guard.handles_.push_back(std::move(h));
        }
        return guard;
    }

    // Saturated or unlimited pool: request every conflicting stream to pause and collect ACKs
    // concurrently under one shared deadline.
    std::vector<std::shared_ptr<PausedStreamHandle>> pending;
    pending.reserve(matching.size());
    for (const auto& st : matching) {
        auto h = std::make_shared<PausedStreamHandle>();
        h->identity = st->identity;
        h->user_input = std::string(user_input);
        h->was_paused = true;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (!st->closed) {
                st->pause_requests.push(h);
                pending.push_back(h);
            }
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + wait_timeout;
    for (;;) {
        bool all_done = true;
        for (const auto& h : pending) {
            std::lock_guard<std::mutex> lk(h->mu);
            if (!h->acknowledged && !h->stale) {
                all_done = false;
                break;
            }
        }
        if (all_done || std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        auto slice = rem.count() > 10 ? std::chrono::milliseconds(10) : rem;
        if (slice.count() > 0) {
            std::this_thread::sleep_for(slice);
        }
    }

    for (auto& h : pending) {
        bool acked = false;
        {
            std::lock_guard<std::mutex> lk(h->mu);
            acked = h->acknowledged && !h->stale;
            if (!acked) {
                // Upstream invariant (preemption.rs): NEVER cancel a healthy stream on ACK timeout.
                // Mark the pause request stale (Resume) and preserve the handle in `guard` as a
                // running stream so abort_all / abort_matching can still reach it if explicitly
                // instructed by the arbitrator.
                h->stale = true;
                h->was_paused = false;
                h->decided = true;
                h->action = llm::PauseAction::Resume;
                h->cv.notify_all();
            }
        }
        if (!acked) {
            async::log_warn("preemption",
                            "Stream '" + h->identity.agent_tag +
                                "' did not acknowledge preemption within deadline; preserving as running");
        }
        guard.handles_.push_back(std::move(h));
    }

    return guard;
}

PreemptionGuard preempt_conflicting_stream_on_backend(
    std::optional<std::string_view> arbitrator_backend,
    std::string_view arbitrator_model,
    std::string_view user_input,
    std::chrono::milliseconds wait_timeout) {
    return pause_conflicting_streams(
        arbitrator_backend.value_or(std::string_view{}),
        arbitrator_model,
        user_input,
        wait_timeout);
}

std::size_t active_stream_count() {
    std::shared_lock<std::shared_mutex> lk(g_streams_mu);
    return g_active_streams.size();
}

} // namespace marmel::orchestrator::preemption

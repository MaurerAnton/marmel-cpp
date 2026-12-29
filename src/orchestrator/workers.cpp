// SPDX-License-Identifier: AGPL-3.0-only
// Active & recently-completed specialist workers registry, context token
// tracking, RAII guards, and cooperative worker pause/resume.
// Rust origin: src/orchestrator/workers.rs + src/orchestrator/worker_pause.rs.

#include "marmel/orchestrator/workers.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/plan_parse.hpp"
#include "marmel/session/session.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/ui/events.hpp"
#include "marmel/ui/session.hpp"

namespace marmel::orchestrator {

namespace {

constexpr std::size_t MAX_RECENT_COMPLETED = 10;
constexpr char KEY_DISAMBIGUATOR = '#';
constexpr std::size_t MAX_KEY_DISAMBIGUATION_RETRIES = 16;

struct WorkerState {
    std::string key;
    ActiveWorkerInfo info;
    std::size_t last_tokens = 0;
    bool is_active = true;
    std::optional<std::uint64_t> completed_seq;
    std::optional<std::chrono::steady_clock::time_point> completed_at;
    std::optional<std::uint64_t> completed_wall_ms;
    std::uint64_t worker_id_seq_value = 0;
    std::optional<pool::QueuePosition> queue_position;
};

struct RegistryLock {
    std::mutex mu;
    std::map<std::string, WorkerState> workers;
    std::map<std::string, std::size_t> active_guard_refs;
};

RegistryLock& registry() {
    static RegistryLock reg;
    return reg;
}

std::atomic<std::uint64_t>& worker_id_seq() {
    static std::atomic<std::uint64_t> seq{1};
    return seq;
}

std::atomic<std::uint64_t>& completed_seq() {
    static std::atomic<std::uint64_t> seq{0};
    return seq;
}

std::uint64_t next_worker_id() {
    return worker_id_seq().fetch_add(1, std::memory_order_seq_cst);
}

WorkerEntry project_entry(const WorkerState& st) {
    WorkerEntry out;
    out.key = st.key;
    out.info = st.info;
    out.last_tokens = st.last_tokens;
    out.is_active = st.is_active;
    out.completed_seq = st.completed_seq;
    out.completed_at = st.completed_at;
    out.completed_wall_ms = st.completed_wall_ms;
    out.worker_id_seq_value = st.worker_id_seq_value;
    out.queue_position = st.queue_position;
    out.paused = worker_pause::is_paused(st.key);
    return out;
}

// Evict oldest completed entries past MAX_RECENT_COMPLETED. Caller must NOT hold registry().mu.
std::size_t evict_completed_ring() {
    std::size_t removed_total = 0;
    auto& reg = registry();
    while (true) {
        std::vector<std::pair<std::string, std::uint64_t>> to_remove;
        {
            std::lock_guard<std::mutex> lock(reg.mu);
            std::vector<std::pair<std::string, std::uint64_t>> completed;
            for (const auto& [k, st] : reg.workers) {
                if (st.completed_seq.has_value()) {
                    completed.emplace_back(k, *st.completed_seq);
                }
            }
            if (completed.size() <= MAX_RECENT_COMPLETED) {
                break;
            }
            std::sort(completed.begin(), completed.end(),
                      [](const auto& a, const auto& b) { return a.second < b.second; });
            const std::size_t over = completed.size() - MAX_RECENT_COMPLETED;
            to_remove.assign(completed.begin(), completed.begin() + static_cast<std::ptrdiff_t>(over));
        }
        bool removed_any = false;
        {
            std::lock_guard<std::mutex> lock(reg.mu);
            for (const auto& [k, seq] : to_remove) {
                (void)seq;
                if (reg.workers.erase(k) > 0) {
                    removed_any = true;
                    ++removed_total;
                }
            }
        }
        if (!removed_any) {
            break;
        }
    }
    return removed_total;
}

WorkerState make_new_worker_state(std::optional<std::string> task_id,
                                  std::string agent_name,
                                  std::string prompt,
                                  std::optional<async::CancelToken> cancel_token,
                                  std::chrono::steady_clock::time_point started_at,
                                  std::size_t initial_tokens,
                                  std::uint64_t worker_id_seq_val) {
    WorkerState st;
    st.info.task_id = std::move(task_id);
    st.info.agent_name = std::move(agent_name);
    st.info.prompt = std::move(prompt);
    st.info.started_at = started_at;
    st.info.started_wall_ms = async::epoch_now_ms();
    st.info.context_tokens = initial_tokens;
    st.info.implementation_turns = 0;
    st.info.validation_rounds = 0;
    st.info.latest_validator_feedback = std::nullopt;
    st.info.status = "In Progress";
    st.info.cancel_token = std::move(cancel_token);
    st.last_tokens = initial_tokens;
    st.is_active = true;
    st.completed_seq = std::nullopt;
    st.completed_at = std::nullopt;
    st.completed_wall_ms = std::nullopt;
    st.worker_id_seq_value = worker_id_seq_val;
    st.queue_position = std::nullopt;
    return st;
}

std::string claim_worker_slot(const std::string& base_key,
                              std::optional<std::string> task_id,
                              std::string agent_name,
                              std::string prompt,
                              std::optional<async::CancelToken> cancel_token,
                              std::chrono::steady_clock::time_point started_at,
                              std::uint64_t worker_id_seq_val) {
    auto& reg = registry();
    std::string key = base_key;
    std::size_t retries = 0;

    while (true) {
        bool need_disambiguate = false;
        std::size_t initial_tokens = 0;
        {
            std::lock_guard<std::mutex> lock(reg.mu);
            auto it = reg.workers.find(key);
            if (it != reg.workers.end()) {
                if (it->second.is_active) {
                    need_disambiguate = true;
                } else {
                    initial_tokens = it->second.last_tokens;
                    WorkerState state = make_new_worker_state(
                        task_id, agent_name, prompt, cancel_token, started_at, initial_tokens,
                        worker_id_seq_val);
                    state.key = key;
                    it->second = std::move(state);
                    return key;
                }
            } else {
                WorkerState state = make_new_worker_state(
                    task_id, agent_name, prompt, cancel_token, started_at, 0,
                    worker_id_seq_val);
                state.key = key;
                reg.workers.emplace(key, std::move(state));
                return key;
            }
        }

        if (need_disambiguate) {
            ++retries;
            std::string disambiguated;
            if (retries <= MAX_KEY_DISAMBIGUATION_RETRIES) {
                disambiguated = base_key + std::string(1, KEY_DISAMBIGUATOR) +
                                std::to_string(next_worker_id());
            } else {
                disambiguated = base_key + std::string(1, KEY_DISAMBIGUATOR) + "u" +
                                async::generate_uuid_v4();
            }
            async::log_warn(
                "marmel::workers",
                "worker registry key '" + key +
                    "' is held by a live worker; allocating '" + disambiguated +
                    "' instead of clobbering its cancellation token");
            key = std::move(disambiguated);
        }
    }
}

notice::WorkerRoutingIdentity worker_identity(const std::string& key,
                                              const ActiveWorkerInfo& info) {
    notice::WorkerRoutingIdentity identity = notice::worker_routing_identity(key);
    std::string_view authoritative_agent = text_util::trim(info.agent_name);
    if (!authoritative_agent.empty()) {
        identity.agent_name = text_util::to_ascii_lower(authoritative_agent);
    }
    if (info.task_id.has_value()) {
        std::string clean = text_util::to_ascii_lower(
            task_id::normalize_task_id_ref(*info.task_id));
        if (!clean.empty()) {
            identity.task_id = std::move(clean);
        }
    }
    return identity;
}

// Cooperative pause state implementation
struct PauseSlot {
    std::mutex mu;
    std::condition_variable cv;
    bool paused = false;
};

struct PauseRegistry {
    std::mutex mu;
    std::map<std::string, std::shared_ptr<PauseSlot>> pauses;
};

PauseRegistry& pause_registry() {
    static PauseRegistry reg;
    return reg;
}

std::shared_ptr<PauseSlot> find_pause_slot(const std::string& key) {
    auto& reg = pause_registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    auto it = reg.pauses.find(key);
    return it == reg.pauses.end() ? nullptr : it->second;
}

struct PauseDisplayGuard {
    explicit PauseDisplayGuard(std::string key) : worker_key(std::move(key)) {}
    ~PauseDisplayGuard() {
        emit_event(ui::Event::subagent_stream_pause(worker_key, false));
    }
    std::string worker_key;
};

} // namespace

// ---------------------------------------------------------------------------
// ActiveWorkerGuard
// ---------------------------------------------------------------------------

ActiveWorkerGuard::ActiveWorkerGuard(std::string key) : key_(std::move(key)) {}

ActiveWorkerGuard::~ActiveWorkerGuard() {
    if (key_.empty()) {
        return;
    }

    bool still_held = false;
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        auto it = reg.active_guard_refs.find(key_);
        if (it != reg.active_guard_refs.end()) {
            if (it->second > 1) {
                --it->second;
                still_held = true;
                // If a final status was set on this guard while nested, still update active entry status
                if (final_status_.has_value()) {
                    auto wit = reg.workers.find(key_);
                    if (wit != reg.workers.end() && wit->second.is_active) {
                        wit->second.info.status = *final_status_;
                    }
                }
            } else {
                reg.active_guard_refs.erase(it);
            }
        }
    }
    if (still_held) {
        return;
    }

    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        auto it = reg.workers.find(key_);
        if (it != reg.workers.end() && it->second.is_active) {
            auto& entry = it->second;
            const std::uint64_t seq = completed_seq().fetch_add(1, std::memory_order_seq_cst);
            entry.last_tokens = entry.info.context_tokens;
            entry.is_active = false;
            entry.completed_seq = seq;
            entry.completed_at = std::chrono::steady_clock::now();
            entry.completed_wall_ms = async::epoch_now_ms();
            entry.queue_position = std::nullopt;
            if (final_status_.has_value()) {
                entry.info.status = *final_status_;
            }
        }
    }

    (void)evict_completed_ring();
    worker_pause::clear(key_);
    notice::reclaim_worker_inbox(key_);

    if (auto journal = session::registry_get(key_)) {
        (void)journal->close();
    }
    ui::session_runner::mark_worker_lifecycle_edge();
}

ActiveWorkerGuard::ActiveWorkerGuard(ActiveWorkerGuard&& other) noexcept
    : key_(std::move(other.key_)), final_status_(std::move(other.final_status_)) {
    other.key_.clear();
    other.final_status_.reset();
}

ActiveWorkerGuard& ActiveWorkerGuard::operator=(ActiveWorkerGuard&& other) noexcept {
    if (this != &other) {
        // Release current guard if any
        if (!key_.empty()) {
            ActiveWorkerGuard tmp(std::move(*this));
            (void)tmp;
        }
        key_ = std::move(other.key_);
        final_status_ = std::move(other.final_status_);
        other.key_.clear();
        other.final_status_.reset();
    }
    return *this;
}

void ActiveWorkerGuard::set_final_status(std::string status) {
    final_status_ = std::move(status);
    if (!key_.empty()) {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        auto it = reg.workers.find(key_);
        if (it != reg.workers.end() && it->second.is_active) {
            it->second.info.status = *final_status_;
        }
    }
}

// ---------------------------------------------------------------------------
// Registration & updates
// ---------------------------------------------------------------------------

ActiveWorkerGuard register_active_worker_with_token(std::string_view agent_name,
                                                    std::optional<std::string_view> task_id,
                                                    std::string_view prompt,
                                                    async::CancelToken cancel_token) {
    std::optional<std::string> clean_task_id;
    if (task_id.has_value()) {
        clean_task_id = task_id::normalize_task_id(*task_id);
    }

    std::string agent_str(agent_name);
    std::string prompt_str(prompt);

    // Ref-counted slot sharing for the exact same (agent_name, task_id, cancel_token).
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        for (auto& [k, st] : reg.workers) {
            if (st.is_active &&
                st.info.agent_name == agent_str &&
                st.info.task_id == clean_task_id &&
                st.info.cancel_token.has_value() &&
                st.info.cancel_token->is_same_token(cancel_token)) {
                st.info.prompt = prompt_str;
                ++reg.active_guard_refs[k];
                ui::session_runner::mark_worker_lifecycle_edge();
                return ActiveWorkerGuard(k);
            }
        }
    }

    const std::uint64_t worker_id = next_worker_id();
    const std::string base_key = clean_task_id.has_value()
                                     ? (agent_str + "-" + *clean_task_id)
                                     : (agent_str + "-w" + std::to_string(worker_id));

    const auto started_at = std::chrono::steady_clock::now();
    std::string key = claim_worker_slot(base_key, clean_task_id, agent_str, prompt_str,
                                        cancel_token, started_at, worker_id);

    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        reg.active_guard_refs[key] = 1;
    }
    ui::session_runner::mark_worker_lifecycle_edge();
    return ActiveWorkerGuard(std::move(key));
}

void update_active_worker_context(std::string_view key, std::size_t tokens) {
    auto& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    const std::string k(key);
    auto it = reg.workers.find(k);
    if (it != reg.workers.end()) {
        it->second.last_tokens = tokens;
        if (it->second.is_active) {
            it->second.info.context_tokens = tokens;
        }
        return;
    }
    // Placeholder for keys with no live entry (preserves legacy token-count tracking)
    WorkerState stub;
    stub.key = k;
    stub.info.task_id = std::nullopt;
    stub.info.agent_name = k;
    stub.info.prompt.clear();
    stub.info.started_at = std::chrono::steady_clock::now();
    stub.info.started_wall_ms = async::epoch_now_ms();
    stub.info.context_tokens = tokens;
    stub.info.implementation_turns = 0;
    stub.info.validation_rounds = 0;
    stub.info.latest_validator_feedback = std::nullopt;
    stub.info.status = "Completed";
    stub.info.cancel_token = std::nullopt;
    stub.last_tokens = tokens;
    stub.is_active = false;
    stub.completed_seq = completed_seq().fetch_add(1, std::memory_order_seq_cst);
    stub.completed_at = std::chrono::steady_clock::now();
    stub.completed_wall_ms = async::epoch_now_ms();
    stub.worker_id_seq_value = 0;
    stub.queue_position = std::nullopt;
    reg.workers.emplace(k, std::move(stub));
}

void update_active_worker_status(std::string_view key, std::string_view status) {
    bool updated = false;
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        auto it = reg.workers.find(std::string(key));
        if (it != reg.workers.end() && it->second.is_active) {
            it->second.info.status = std::string(status);
            updated = true;
        }
    }
    if (updated) {
        ui::session_runner::mark_worker_lifecycle_edge();
    }
}

void increment_worker_implementation_turns(std::string_view key) {
    auto& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    auto it = reg.workers.find(std::string(key));
    if (it != reg.workers.end() && it->second.is_active) {
        ++it->second.info.implementation_turns;
    }
}

void record_worker_validation_round(std::string_view key,
                                    std::optional<std::string_view> feedback) {
    auto& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    auto it = reg.workers.find(std::string(key));
    if (it != reg.workers.end() && it->second.is_active) {
        ++it->second.info.validation_rounds;
        if (feedback.has_value()) {
            it->second.info.latest_validator_feedback = std::string(*feedback);
        }
    }
}

void set_active_worker_queue_position(std::string_view key,
                                      std::optional<pool::QueuePosition> position) {
    auto& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    auto it = reg.workers.find(std::string(key));
    if (it != reg.workers.end() && it->second.is_active) {
        it->second.queue_position = position;
    }
}

void set_worker_queue_position(std::string_view agent_name,
                               std::optional<std::string_view> task_id,
                               std::optional<pool::QueuePosition> position) {
    if (!task_id.has_value()) {
        return;
    }
    auto clean_task = task_id::normalize_task_id(*task_id);
    if (!clean_task.has_value()) {
        return;
    }
    const std::string base_key = std::string(agent_name) + "-" + *clean_task;
    const std::string prefixed = base_key + std::string(1, KEY_DISAMBIGUATOR);

    std::string target_key;
    bool ambiguous = false;
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        auto nat = reg.workers.find(base_key);
        if (nat != reg.workers.end() && nat->second.is_active) {
            nat->second.queue_position = position;
            return;
        }
        for (const auto& [k, st] : reg.workers) {
            if (st.is_active && k.rfind(prefixed, 0) == 0) {
                if (target_key.empty()) {
                    target_key = k;
                } else {
                    ambiguous = true;
                    break;
                }
            }
        }
        if (!ambiguous && !target_key.empty()) {
            auto it = reg.workers.find(target_key);
            if (it != reg.workers.end() && it->second.is_active) {
                it->second.queue_position = position;
            }
            return;
        }
    }
    if (ambiguous) {
        async::log_debug(
            "marmel::workers",
            "queue report is ambiguous across live registrations of identity agent=" +
                std::string(agent_name) + " task=" + *clean_task +
                "; leaving queue state untouched");
    }
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

bool has_active_workers() {
    auto& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    for (const auto& [k, st] : reg.workers) {
        (void)k;
        if (st.is_active) {
            return true;
        }
    }
    return false;
}

std::vector<WorkerEntry> list_all_workers() {
    std::vector<WorkerState> snapshot;
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        snapshot.reserve(reg.workers.size());
        for (const auto& [k, st] : reg.workers) {
            (void)k;
            snapshot.push_back(st);
        }
    }
    std::vector<WorkerEntry> out;
    out.reserve(snapshot.size());
    for (auto& st : snapshot) {
        out.push_back(project_entry(st));
    }
    std::sort(out.begin(), out.end(),
              [](const WorkerEntry& a, const WorkerEntry& b) { return a.key < b.key; });
    return out;
}

std::vector<WorkerEntry> list_active_workers() {
    std::vector<WorkerState> snapshot;
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        for (const auto& [k, st] : reg.workers) {
            (void)k;
            if (st.is_active) {
                snapshot.push_back(st);
            }
        }
    }
    std::vector<WorkerEntry> out;
    out.reserve(snapshot.size());
    for (auto& st : snapshot) {
        out.push_back(project_entry(st));
    }
    std::sort(out.begin(), out.end(),
              [](const WorkerEntry& a, const WorkerEntry& b) { return a.key < b.key; });
    return out;
}

std::optional<WorkerEntry> get_worker_entry(std::string_view key) {
    WorkerState snapshot;
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        auto it = reg.workers.find(std::string(key));
        if (it == reg.workers.end()) {
            return std::nullopt;
        }
        snapshot = it->second;
    }
    return project_entry(snapshot);
}

std::size_t get_active_worker_tokens(std::string_view key) {
    auto& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    auto it = reg.workers.find(std::string(key));
    if (it == reg.workers.end()) {
        return 0;
    }
    return it->second.last_tokens;
}

std::vector<std::string> active_worker_keys_for_token(const async::CancelToken& token) {
    std::vector<std::string> out;
    auto& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    for (const auto& [k, st] : reg.workers) {
        if (st.is_active && st.info.cancel_token.has_value() &&
            st.info.cancel_token->is_same_token(token)) {
            out.push_back(k);
        }
    }
    return out;
}

bool with_live_worker(std::string_view key, const std::function<void()>& fn) {
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        auto it = reg.workers.find(std::string(key));
        if (it == reg.workers.end()) {
            return false;
        }
        const auto& st = it->second;
        if (!st.is_active) {
            return false;
        }
        // Leading segment of agent_name must be a recognized agent role
        std::string_view agent_view = st.info.agent_name;
        auto dash = agent_view.find('-');
        std::string_view leading =
            dash == std::string_view::npos ? agent_view : agent_view.substr(0, dash);
        if (!agents::agent_from_str(leading).has_value()) {
            return false;
        }
        if (!st.info.cancel_token.has_value() || st.info.cancel_token->is_cancelled()) {
            return false;
        }
    }
    if (fn) {
        fn();
    }
    return true;
}

// ---------------------------------------------------------------------------
// Cancellation
// ---------------------------------------------------------------------------

bool cancel_worker(std::string_view key_or_task_id) {
    const std::string target(key_or_task_id);
    std::vector<std::pair<std::string, std::optional<async::CancelToken>>> to_cancel;
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        for (const auto& [k, st] : reg.workers) {
            if (!st.is_active) {
                continue;
            }
            auto identity = worker_identity(k, st.info);
            if (identity.routes(target)) {
                to_cancel.emplace_back(k, st.info.cancel_token);
            }
        }
    }
    const bool found = !to_cancel.empty();
    for (auto& [key, tok] : to_cancel) {
        if (tok.has_value()) {
            tok->cancel();
        }
        update_active_worker_status(key, "Aborted");
        emit_status("[Steering] Cancelled active specialist worker '" + key + "'");
    }
    return found;
}

bool cancel_active_worker(std::optional<std::string_view> target_agent,
                          std::optional<std::string_view> target_task_id) {
    const bool has_agent = target_agent.has_value() && !text_util::trim(*target_agent).empty();
    const bool has_task = target_task_id.has_value() && !text_util::trim(*target_task_id).empty();
    if (!has_agent && !has_task) {
        return false;
    }
    std::vector<std::pair<std::string, std::optional<async::CancelToken>>> to_cancel;
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        for (const auto& [k, st] : reg.workers) {
            if (!st.is_active) {
                continue;
            }
            auto identity = worker_identity(k, st.info);
            const bool match_agent = !has_agent || identity.routes(*target_agent);
            const bool match_task = !has_task || identity.routes(*target_task_id);
            if (match_agent && match_task) {
                to_cancel.emplace_back(k, st.info.cancel_token);
            }
        }
    }
    const bool found = !to_cancel.empty();
    for (auto& [key, tok] : to_cancel) {
        if (tok.has_value()) {
            tok->cancel();
        }
        update_active_worker_status(key, "Aborted");
        emit_status("[Steering] Cancelled active specialist worker '" + key + "'");
    }
    return found;
}

void cancel_all_active_workers() {
    std::vector<std::pair<std::string, std::optional<async::CancelToken>>> to_cancel;
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        for (const auto& [k, st] : reg.workers) {
            if (st.is_active) {
                to_cancel.emplace_back(k, st.info.cancel_token);
            }
        }
    }
    for (auto& [key, tok] : to_cancel) {
        if (tok.has_value()) {
            tok->cancel();
        }
        update_active_worker_status(key, "Aborted");
        emit_status("[Steering] Aborted active specialist worker '" + key + "'");
    }
}

// ---------------------------------------------------------------------------
// Restore & lifecycle floors
// ---------------------------------------------------------------------------

std::size_t insert_restored_worker(WorkerEntry entry) {
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        auto it = reg.workers.find(entry.key);
        if (it != reg.workers.end() && it->second.is_active) {
            return 0;
        }
        WorkerState st;
        st.key = entry.key;
        st.info = std::move(entry.info);
        st.last_tokens = entry.last_tokens;
        st.is_active = !entry.completed_seq.has_value();
        st.completed_seq = entry.completed_seq;
        st.completed_at = entry.completed_at;
        st.completed_wall_ms = entry.completed_wall_ms;
        st.worker_id_seq_value = entry.worker_id_seq_value;
        st.queue_position = entry.queue_position;
        reg.workers[entry.key] = std::move(st);
    }
    return evict_completed_ring();
}

std::size_t enforce_completed_ring_cap() {
    return evict_completed_ring();
}

std::optional<WorkerEntry> retire_worker_entry(std::string_view key) {
    std::optional<WorkerState> removed;
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        auto it = reg.workers.find(std::string(key));
        if (it != reg.workers.end()) {
            removed = std::move(it->second);
            reg.workers.erase(it);
        }
        reg.active_guard_refs.erase(std::string(key));
    }
    if (!removed.has_value()) {
        return std::nullopt;
    }
    return project_entry(*removed);
}

std::optional<std::uint64_t> retire_restored_worker(std::string_view key) {
    std::optional<std::uint64_t> seq_out;
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        auto it = reg.workers.find(std::string(key));
        if (it == reg.workers.end()) {
            return std::nullopt;
        }
        auto& entry = it->second;
        if (!entry.is_active) {
            seq_out = entry.completed_seq.value_or(0);
        } else {
            const std::uint64_t seq = completed_seq().fetch_add(1, std::memory_order_seq_cst);
            entry.last_tokens = entry.info.context_tokens;
            entry.is_active = false;
            entry.completed_seq = seq;
            entry.completed_at = std::chrono::steady_clock::now();
            entry.completed_wall_ms = async::epoch_now_ms();
            const std::string& st = entry.info.status;
            const bool already_terminal =
                st.rfind("Aborted", 0) == 0 ||
                st.rfind("Failed", 0) == 0 ||
                st == "Completed" ||
                st == "Approved" ||
                st == "Approved (validated)";
            if (!already_terminal) {
                entry.info.status = "Retired after restart";
            }
            entry.queue_position = std::nullopt;
            seq_out = seq;
        }
        reg.active_guard_refs.erase(std::string(key));
    }
    (void)evict_completed_ring();
    notice::reclaim_worker_inbox(key);
    worker_pause::clear(key);
    ui::session_runner::mark_worker_lifecycle_edge();
    return seq_out;
}

void seed_worker_id_floor(std::uint64_t floor) {
    auto& seq = worker_id_seq();
    std::uint64_t current = seq.load(std::memory_order_seq_cst);
    while (current < floor &&
           !seq.compare_exchange_weak(current, floor, std::memory_order_seq_cst)) {
    }
}

std::uint64_t worker_id_floor() {
    return worker_id_seq().load(std::memory_order_seq_cst);
}

void seed_completed_seq_floor(std::uint64_t floor) {
    auto& seq = completed_seq();
    std::uint64_t current = seq.load(std::memory_order_seq_cst);
    while (current < floor &&
           !seq.compare_exchange_weak(current, floor, std::memory_order_seq_cst)) {
    }
}

std::uint64_t completed_seq_floor() {
    return completed_seq().load(std::memory_order_seq_cst);
}

void clear_all_workers_for_test() {
    {
        auto& reg = registry();
        std::lock_guard<std::mutex> lock(reg.mu);
        reg.workers.clear();
        reg.active_guard_refs.clear();
    }
    auto& preg = pause_registry();
    std::lock_guard<std::mutex> plock(preg.mu);
    preg.pauses.clear();
}

// ---------------------------------------------------------------------------
// worker_pause
// ---------------------------------------------------------------------------

namespace worker_pause {

std::optional<std::string> set_paused(std::string_view worker_key, bool paused) {
    const std::string key(worker_key);
    bool ok = with_live_worker(key, [&]() {
        auto& preg = pause_registry();
        std::shared_ptr<PauseSlot> slot;
        {
            std::lock_guard<std::mutex> lock(preg.mu);
            auto& ptr = preg.pauses[key];
            if (!ptr) {
                ptr = std::make_shared<PauseSlot>();
            }
            slot = ptr;
        }
        {
            std::lock_guard<std::mutex> lock(slot->mu);
            slot->paused = paused;
        }
        slot->cv.notify_all();
    });
    if (!ok) {
        return "No live subagent with worker_key '" + key + "'";
    }
    return std::nullopt;
}

bool is_paused(std::string_view worker_key) {
    auto slot = find_pause_slot(std::string(worker_key));
    if (!slot) {
        return false;
    }
    std::lock_guard<std::mutex> lock(slot->mu);
    return slot->paused;
}

std::optional<std::string> paused_key_for_token(const async::CancelToken& token) {
    for (const auto& key : active_worker_keys_for_token(token)) {
        if (is_paused(key)) {
            return key;
        }
    }
    return std::nullopt;
}

void clear(std::string_view worker_key) {
    std::shared_ptr<PauseSlot> removed;
    {
        auto& preg = pause_registry();
        std::lock_guard<std::mutex> lock(preg.mu);
        auto it = preg.pauses.find(std::string(worker_key));
        if (it != preg.pauses.end()) {
            removed = it->second;
            preg.pauses.erase(it);
        }
    }
    if (removed) {
        {
            std::lock_guard<std::mutex> lock(removed->mu);
            removed->paused = false;
        }
        removed->cv.notify_all();
    }
}

bool wait(std::string_view worker_key, const async::CancelToken& token) {
    auto slot = find_pause_slot(std::string(worker_key));
    if (!slot) {
        return true;
    }
    {
        std::lock_guard<std::mutex> lock(slot->mu);
        if (!slot->paused) {
            return true;
        }
    }

    emit_event(ui::Event::subagent_stream_pause(std::string(worker_key), true));
    PauseDisplayGuard display_guard{std::string(worker_key)};

    std::unique_lock<std::mutex> lock(slot->mu);
    while (slot->paused && !token.is_cancelled()) {
        slot->cv.wait_for(lock, std::chrono::milliseconds(20));
    }
    return !token.is_cancelled();
}

bool wait_for_current_worker() {
    auto token_opt = current_worker_token();
    if (!token_opt.has_value()) {
        return true;
    }
    const async::CancelToken token = *token_opt;
    while (auto key = paused_key_for_token(token)) {
        if (!wait(*key, token)) {
            return false;
        }
    }
    return true;
}

} // namespace worker_pause

} // namespace marmel::orchestrator

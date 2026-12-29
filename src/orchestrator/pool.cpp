// SPDX-License-Identifier: AGPL-3.0-only
// Process-global concurrency pool for LLM sessions: per-(backend_url, model)
// FIFO semaphores, internal reserve slots for SteerArbitrator/NoticeEval,
// multi-backend spillover & round-robin balancing, and unhealthy cooldown.
// Rust origin: src/orchestrator/pool.rs.

#include "marmel/orchestrator/pool.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/orchestrator/bus.hpp"

namespace marmel::orchestrator::pool {

namespace {

constexpr auto QUEUE_POSITION_REFRESH = std::chrono::milliseconds(250);

std::string key_label(const PoolKey& key) {
    return key.first + " + " + key.second;
}

std::string_view call_class_label(CallClass c) noexcept {
    switch (c) {
        case CallClass::Manager: return "manager_turn";
        case CallClass::Specialist: return "specialist";
        case CallClass::Validator: return "validator";
        case CallClass::PromptArchitect: return "prompt_architect";
        case CallClass::SteerArbitrator: return "steer_arbitrator";
        case CallClass::NoticeEval: return "notice_eval";
    }
    return "unclassified";
}

thread_local std::optional<CallContext> tl_call_context;

// Global pool registry
struct PoolRegistry {
    std::mutex mu;
    std::map<PoolKey, std::shared_ptr<PoolEntry>> pools;
};

PoolRegistry& pool_registry() {
    static PoolRegistry reg;
    return reg;
}

std::shared_ptr<PoolEntry> find_pool_entry(const PoolKey& key) {
    auto& reg = pool_registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    auto it = reg.pools.find(key);
    return it == reg.pools.end() ? nullptr : it->second;
}

// Active workers, unhealthy backends, selection
struct BackendState {
    std::mutex mu;
    std::map<PoolKey, std::size_t> active_workers;
    std::map<std::string, std::chrono::steady_clock::time_point> unhealthy_backends;
};

BackendState& backend_state() {
    static BackendState st;
    return st;
}

std::mutex& selection_mutex() {
    static std::mutex mu;
    return mu;
}

std::atomic<std::size_t>& rr_unmetered() {
    static std::atomic<std::size_t> counter{0};
    return counter;
}

} // namespace

// ---------------------------------------------------------------------------
// Basic helpers
// ---------------------------------------------------------------------------

PoolKey pool_key(std::string_view backend_url, std::string_view model) {
    std::string norm_url = config::backend_key(backend_url);
    std::string_view trimmed_model = model;
    while (!trimmed_model.empty() &&
           (trimmed_model.front() == ' ' || trimmed_model.front() == '\t' ||
            trimmed_model.front() == '\r' || trimmed_model.front() == '\n')) {
        trimmed_model.remove_prefix(1);
    }
    while (!trimmed_model.empty() &&
           (trimmed_model.back() == ' ' || trimmed_model.back() == '\t' ||
            trimmed_model.back() == '\r' || trimmed_model.back() == '\n')) {
        trimmed_model.remove_suffix(1);
    }
    return PoolKey{std::move(norm_url), std::string(trimmed_model)};
}

std::chrono::seconds queue_wait_timeout() noexcept {
    return std::chrono::seconds(QUEUE_WAIT_TIMEOUT_SECS);
}

std::chrono::seconds internal_queue_wait() noexcept {
    return std::chrono::seconds(INTERNAL_QUEUE_WAIT_SECS);
}

std::string PoolError::message() const {
    switch (kind) {
        case PoolErrorKind::Cancelled:
            return "session slot wait for " + key + " was cancelled";
        case PoolErrorKind::QueueTimeout:
            return "queue wait for " + backend + " + " + model + " expired after " +
                   std::to_string(waited_secs) + "s: cap " + std::to_string(cap) + ", " +
                   std::to_string(waiting) + " session(s) queued (including this one)";
        case PoolErrorKind::PoolClosed:
            return "session slot pool for " + key + " was closed";
    }
    return "session slot pool for " + key + " was closed";
}

bool is_internal_reserve_class(CallClass c) noexcept {
    return c == CallClass::SteerArbitrator || c == CallClass::NoticeEval;
}

std::string CallContext::describe() const {
    std::string out(call_class_label(call_class));
    if (agent.has_value() && task_id.has_value()) {
        out += " " + std::string(agents::agent_as_str(*agent)) + " [" + *task_id + "]";
    } else if (agent.has_value()) {
        out += " " + std::string(agents::agent_as_str(*agent));
    } else if (task_id.has_value()) {
        out += " [" + *task_id + "]";
    }
    return out;
}

std::optional<std::pair<std::string, std::optional<std::string>>> CallContext::delegation_owner() const {
    if (!agent.has_value()) {
        return std::nullopt;
    }
    std::string name(agents::agent_as_str(*agent));
    if (name.empty() || name == "manager") {
        return std::nullopt;
    }
    return std::make_pair(std::move(name), task_id);
}

std::optional<CallContext> current_call_context() {
    return tl_call_context;
}

ScopedCallContext::ScopedCallContext(CallContext ctx) {
    prev_ = tl_call_context;
    tl_call_context = std::move(ctx);
}

ScopedCallContext::~ScopedCallContext() {
    tl_call_context = std::move(prev_);
}

// ---------------------------------------------------------------------------
// PoolEntry::Impl
// ---------------------------------------------------------------------------

struct WaitNode {
    std::mutex mu;
    std::condition_variable cv;
    bool granted = false;
    bool cancelled = false;
};

struct PoolEntry::Impl {
    mutable std::mutex mu;
    std::size_t available = 0;
    std::size_t reserve_available = 0;
    std::uint64_t next_ticket = 0;

    // Ordered by ticket (FIFO)
    std::map<std::uint64_t, std::shared_ptr<WaitNode>> waiting;
    std::deque<std::shared_ptr<WaitNode>> reserve_waiters;

    void register_cancel_watchers(const async::CancelToken* worker_cancel,
                                  const async::CancelToken& global_token,
                                  const std::shared_ptr<WaitNode>& node) {
        auto wake = [weak = std::weak_ptr<WaitNode>(node)]() {
            if (auto n = weak.lock()) {
                std::lock_guard<std::mutex> lk(n->mu);
                n->cancelled = true;
                n->cv.notify_all();
            }
        };
        if (worker_cancel) {
            worker_cancel->on_cancel(wake);
        }
        global_token.on_cancel(wake);
    }

    void grant_reserve_locked(std::shared_ptr<WaitNode>& out) {
        if (!reserve_waiters.empty()) {
            out = std::move(reserve_waiters.front());
            reserve_waiters.pop_front();
            reserve_available = 0;
        }
    }
};

PoolEntry::PoolEntry(PoolKey key, std::size_t limit)
    : key_(std::move(key)),
      limit_(std::max<std::size_t>(limit, config::MIN_MAX_SESSIONS)),
      impl_(std::make_unique<Impl>()) {
    impl_->available = limit_;
    impl_->reserve_available = INTERNAL_RESERVE_CAPACITY;
}

std::size_t PoolEntry::available() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->available;
}

std::size_t PoolEntry::waiting() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->waiting.size();
}

std::size_t PoolEntry::reserve_available() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->reserve_available;
}

PoolSnapshot PoolEntry::snapshot() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    PoolSnapshot snap;
    snap.limit = limit_;
    snap.available = impl_->available;
    snap.waiting = impl_->waiting.size();
    snap.reserve_available = impl_->reserve_available;
    return snap;
}

SlotWaitResult PoolEntry::wait_for_slot(std::chrono::milliseconds timeout,
                                        const async::CancelToken* cancel,
                                        PositionReporter reporter) {
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + timeout;
    const std::string label = key_label(key_);

    std::shared_ptr<WaitNode> node;
    std::uint64_t ticket = 0;
    QueuePosition last_positions{};

    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        // Fast path: free permit AND nobody queued ahead in ledger.
        if (impl_->waiting.empty() && impl_->available > 0) {
            --impl_->available;
            SessionPermit permit(shared_from_this(), std::chrono::milliseconds{0});
            SlotWaitResult res;
            res.permit = std::move(permit);
            return res;
        }

        node = std::make_shared<WaitNode>();
        ticket = impl_->next_ticket++;
        impl_->waiting.emplace(ticket, node);

        // Compute initial FIFO rank
        std::size_t ahead = 0;
        for (const auto& [t, w] : impl_->waiting) {
            (void)w;
            if (t < ticket) {
                ++ahead;
            }
        }
        last_positions = QueuePosition{ahead + 1, impl_->waiting.size()};
    }

    if (reporter) {
        reporter(last_positions);
    }

    const auto call_desc = current_call_context().has_value()
                               ? current_call_context()->describe()
                               : std::string("unclassified");
    async::log_debug(
        "marmel::pool",
        "session queued waiting for slot key=" + label +
            " position=" + std::to_string(last_positions.position) +
            " of=" + std::to_string(last_positions.of) +
            " cap=" + std::to_string(limit_) + " call=" + call_desc);

    const auto global_token = global_cancellation_token();
    impl_->register_cancel_watchers(cancel, global_token, node);

    auto leave_or_detect_granted = [&]() -> bool {
        std::lock_guard<std::mutex> lock(impl_->mu);
        auto it = impl_->waiting.find(ticket);
        if (it != impl_->waiting.end()) {
            impl_->waiting.erase(it);
            return false;
        }
        // Already popped and granted by release_session_permit().
        return true;
    };

    std::unique_lock<std::mutex> node_lock(node->mu);
    while (true) {
        if (node->cancelled || (cancel && cancel->is_cancelled()) || is_globally_cancelled()) {
            node_lock.unlock();
            if (leave_or_detect_granted()) {
                release_session_permit();
            }
            SlotWaitResult res;
            PoolError err;
            err.kind = PoolErrorKind::Cancelled;
            err.key = label;
            res.error = std::move(err);
            return res;
        }

        if (node->granted) {
            node_lock.unlock();
            const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
            SessionPermit permit(shared_from_this(), waited);
            SlotWaitResult res;
            res.permit = std::move(permit);
            return res;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            node_lock.unlock();
            const bool was_granted = leave_or_detect_granted();
            if (was_granted) {
                release_session_permit();
            }
            std::size_t waiting_now = 0;
            {
                std::lock_guard<std::mutex> lock(impl_->mu);
                waiting_now = impl_->waiting.size();
            }
            const auto waited_secs = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(now - started).count());
            async::log_warn(
                "marmel::pool",
                "queue wait expired; failing backend call key=" + label +
                    " cap=" + std::to_string(limit_) +
                    " waiting=" + std::to_string(waiting_now) +
                    " waited_secs=" + std::to_string(waited_secs));
            SlotWaitResult res;
            PoolError err;
            err.kind = PoolErrorKind::QueueTimeout;
            err.key = label;
            err.backend = key_.first;
            err.model = key_.second;
            err.cap = limit_;
            err.waiting = waiting_now;
            err.waited_secs = waited_secs;
            res.error = std::move(err);
            return res;
        }

        const auto next_wake = reporter
                                   ? std::min(deadline, now + QUEUE_POSITION_REFRESH)
                                   : deadline;
        const bool woken = node->cv.wait_until(node_lock, next_wake, [&] {
            return node->granted || node->cancelled;
        });

        if (!woken && reporter) {
            // Refresh queue position while waiting
            std::optional<QueuePosition> next_pos;
            {
                std::lock_guard<std::mutex> lock(impl_->mu);
                auto it = impl_->waiting.find(ticket);
                if (it != impl_->waiting.end()) {
                    std::size_t ahead = 0;
                    for (const auto& [t, w] : impl_->waiting) {
                        (void)w;
                        if (t < ticket) {
                            ++ahead;
                        }
                    }
                    next_pos = QueuePosition{ahead + 1, impl_->waiting.size()};
                }
            }
            if (next_pos.has_value() && *next_pos != last_positions) {
                last_positions = *next_pos;
                node_lock.unlock();
                reporter(last_positions);
                node_lock.lock();
            }
        }
    }
}

void PoolEntry::release_session_permit() {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->waiting.empty()) {
        auto it = impl_->waiting.begin();
        auto next = std::move(it->second);
        impl_->waiting.erase(it);
        std::lock_guard<std::mutex> nlock(next->mu);
        next->granted = true;
        next->cv.notify_all();
    } else {
        ++impl_->available;
    }
}

ReserveOutcome PoolEntry::acquire_reserve(std::chrono::milliseconds timeout,
                                          const async::CancelToken* cancel) {
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + timeout;
    const std::string label = key_label(key_);

    std::shared_ptr<WaitNode> node;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        if (impl_->reserve_waiters.empty() && impl_->reserve_available > 0) {
            --impl_->reserve_available;
            ReserveOutcome out;
            out.kind = ReserveOutcomeKind::Acquired;
            out.permit = ReservePermit(shared_from_this());
            return out;
        }
        node = std::make_shared<WaitNode>();
        impl_->reserve_waiters.push_back(node);
    }

    const auto global_token = global_cancellation_token();
    impl_->register_cancel_watchers(cancel, global_token, node);

    auto leave_or_detect_granted = [&]() -> bool {
        std::lock_guard<std::mutex> lock(impl_->mu);
        auto it = std::find(impl_->reserve_waiters.begin(), impl_->reserve_waiters.end(), node);
        if (it != impl_->reserve_waiters.end()) {
            impl_->reserve_waiters.erase(it);
            return false;
        }
        return true;
    };

    std::unique_lock<std::mutex> node_lock(node->mu);
    while (true) {
        if (node->cancelled || (cancel && cancel->is_cancelled()) || is_globally_cancelled()) {
            node_lock.unlock();
            if (leave_or_detect_granted()) {
                release_reserve_permit();
            }
            ReserveOutcome out;
            out.kind = ReserveOutcomeKind::Cancelled;
            return out;
        }

        if (node->granted) {
            node_lock.unlock();
            ReserveOutcome out;
            out.kind = ReserveOutcomeKind::Acquired;
            out.permit = ReservePermit(shared_from_this());
            return out;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            node_lock.unlock();
            const bool was_granted = leave_or_detect_granted();
            if (was_granted) {
                release_reserve_permit();
            }
            const auto waited_secs = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(now - started).count());
            async::log_warn(
                "marmel::pool",
                "internal reserve slot busy; running call un-metered key=" + label +
                    " waited_secs=" + std::to_string(waited_secs) +
                    " reserve_capacity=" + std::to_string(INTERNAL_RESERVE_CAPACITY));
            ReserveOutcome out;
            out.kind = ReserveOutcomeKind::FailedOpen;
            return out;
        }

        node->cv.wait_until(node_lock, deadline, [&] {
            return node->granted || node->cancelled;
        });
    }
}

void PoolEntry::release_reserve_permit() {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->reserve_waiters.empty()) {
        auto next = std::move(impl_->reserve_waiters.front());
        impl_->reserve_waiters.pop_front();
        std::lock_guard<std::mutex> nlock(next->mu);
        next->granted = true;
        next->cv.notify_all();
    } else {
        ++impl_->reserve_available;
    }
}

// ---------------------------------------------------------------------------
// SessionPermit & ReservePermit
// ---------------------------------------------------------------------------

SessionPermit::SessionPermit(std::shared_ptr<PoolEntry> entry, std::chrono::milliseconds waited)
    : entry_(std::move(entry)), waited_(waited) {}

SessionPermit::~SessionPermit() {
    if (entry_) {
        entry_->release_session_permit();
    }
}

SessionPermit::SessionPermit(SessionPermit&& other) noexcept
    : entry_(std::move(other.entry_)), waited_(other.waited_) {
    other.waited_ = std::chrono::milliseconds{0};
}

SessionPermit& SessionPermit::operator=(SessionPermit&& other) noexcept {
    if (this != &other) {
        if (entry_) {
            entry_->release_session_permit();
        }
        entry_ = std::move(other.entry_);
        waited_ = other.waited_;
        other.waited_ = std::chrono::milliseconds{0};
    }
    return *this;
}

const std::string& SessionPermit::backend() const {
    static const std::string empty;
    return entry_ ? entry_->key().first : empty;
}

const std::string& SessionPermit::model() const {
    static const std::string empty;
    return entry_ ? entry_->key().second : empty;
}

std::size_t SessionPermit::limit() const {
    return entry_ ? entry_->limit() : 0;
}

std::size_t SessionPermit::available_permits() const {
    return entry_ ? entry_->available() : 0;
}

ReservePermit::ReservePermit(std::shared_ptr<PoolEntry> entry)
    : entry_(std::move(entry)) {}

ReservePermit::~ReservePermit() {
    if (entry_) {
        entry_->release_reserve_permit();
    }
}

ReservePermit::ReservePermit(ReservePermit&& other) noexcept
    : entry_(std::move(other.entry_)) {}

ReservePermit& ReservePermit::operator=(ReservePermit&& other) noexcept {
    if (this != &other) {
        if (entry_) {
            entry_->release_reserve_permit();
        }
        entry_ = std::move(other.entry_);
    }
    return *this;
}

const PoolKey& ReservePermit::key() const {
    static const PoolKey empty;
    return entry_ ? entry_->key() : empty;
}

std::size_t ReservePermit::reserve_available() const {
    return entry_ ? entry_->reserve_available() : 0;
}

// ---------------------------------------------------------------------------
// Global pool accessors
// ---------------------------------------------------------------------------

std::shared_ptr<PoolEntry> entry_with_limit(std::string_view backend_url,
                                            std::string_view model,
                                            std::size_t limit) {
    const PoolKey key = pool_key(backend_url, model);
    const std::size_t effective_limit = std::max<std::size_t>(limit, config::MIN_MAX_SESSIONS);

    auto& reg = pool_registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    auto it = reg.pools.find(key);
    if (it != reg.pools.end()) {
        if (it->second->limit() != effective_limit) {
            async::log_debug(
                "marmel::pool",
                "concurrency cap already fixed for " + key_label(key) +
                    "; applied=" + std::to_string(it->second->limit()) +
                    " configured=" + std::to_string(limit));
        }
        return it->second;
    }

    auto entry = std::make_shared<PoolEntry>(key, effective_limit);
    async::log_debug(
        "marmel::pool",
        "concurrency pool opened for " + key_label(key) +
            " cap=" + std::to_string(entry->limit()));
    reg.pools.emplace(key, entry);
    return entry;
}

std::shared_ptr<PoolEntry> entry_for(std::string_view backend_url, std::string_view model) {
    auto limit = config::effective_max_sessions(backend_url);
    if (!limit.has_value()) {
        return nullptr;
    }
    if (*limit < config::MIN_MAX_SESSIONS) {
        async::log_warn(
            "marmel::pool",
            "ignoring concurrency cap below usable minimum; running unlimited backend=" +
                std::string(backend_url) + " model=" + std::string(model));
        return nullptr;
    }
    return entry_with_limit(backend_url, model, *limit);
}

std::optional<PoolSnapshot> pool_snapshot(std::string_view backend_url, std::string_view model) {
    auto entry = entry_for(backend_url, model);
    if (!entry) {
        return std::nullopt;
    }
    return entry->snapshot();
}

bool has_spare_session_capacity(std::string_view backend_url, std::string_view model) {
    auto limit = config::effective_max_sessions(backend_url);
    if (!limit.has_value() || *limit < config::MIN_MAX_SESSIONS) {
        return false;
    }
    const PoolKey key = pool_key(backend_url, model);
    const std::size_t active = active_worker_count(backend_url, model);
    if (active >= *limit) {
        return false;
    }
    auto entry = find_pool_entry(key);
    if (!entry) {
        return true;
    }
    return entry->waiting() == 0 && entry->available() > 0;
}

std::size_t open_pool_count() {
    auto& reg = pool_registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    return reg.pools.size();
}

void clear_all_pools_for_test() {
    auto& reg = pool_registry();
    std::lock_guard<std::mutex> lock(reg.mu);
    reg.pools.clear();
}

// ---------------------------------------------------------------------------
// Active worker leases & health / spillover
// ---------------------------------------------------------------------------

std::size_t active_worker_count(std::string_view backend_url, std::string_view model) {
    const PoolKey key = pool_key(backend_url, model);
    auto& st = backend_state();
    std::lock_guard<std::mutex> lock(st.mu);
    auto it = st.active_workers.find(key);
    return it == st.active_workers.end() ? 0 : it->second;
}

void reset_active_workers() {
    auto& st = backend_state();
    std::lock_guard<std::mutex> lock(st.mu);
    st.active_workers.clear();
}

WorkerLease::WorkerLease(std::string_view backend_url, std::string_view model)
    : key_(pool_key(backend_url, model)), active_(true) {
    auto& st = backend_state();
    std::lock_guard<std::mutex> lock(st.mu);
    auto& count = st.active_workers[key_];
    ++count;
}

WorkerLease::~WorkerLease() {
    if (active_) {
        auto& st = backend_state();
        std::lock_guard<std::mutex> lock(st.mu);
        auto it = st.active_workers.find(key_);
        if (it != st.active_workers.end() && it->second > 0) {
            --it->second;
        }
        active_ = false;
    }
}

WorkerLease::WorkerLease(WorkerLease&& other) noexcept
    : key_(std::move(other.key_)), active_(other.active_) {
    other.active_ = false;
}

WorkerLease& WorkerLease::operator=(WorkerLease&& other) noexcept {
    if (this != &other) {
        if (active_) {
            auto& st = backend_state();
            std::lock_guard<std::mutex> lock(st.mu);
            auto it = st.active_workers.find(key_);
            if (it != st.active_workers.end() && it->second > 0) {
                --it->second;
            }
        }
        key_ = std::move(other.key_);
        active_ = other.active_;
        other.active_ = false;
    }
    return *this;
}

void mark_backend_unhealthy(std::string_view backend_url) {
    const std::string key = config::backend_key(backend_url);
    auto& st = backend_state();
    std::lock_guard<std::mutex> lock(st.mu);
    st.unhealthy_backends[key] = std::chrono::steady_clock::now();
}

void mark_backend_healthy(std::string_view backend_url) {
    const std::string key = config::backend_key(backend_url);
    auto& st = backend_state();
    std::lock_guard<std::mutex> lock(st.mu);
    st.unhealthy_backends.erase(key);
}

bool is_backend_healthy(std::string_view backend_url) {
    const std::string key = config::backend_key(backend_url);
    auto& st = backend_state();
    std::lock_guard<std::mutex> lock(st.mu);
    auto it = st.unhealthy_backends.find(key);
    if (it != st.unhealthy_backends.end()) {
        const auto elapsed = std::chrono::steady_clock::now() - it->second;
        if (elapsed < std::chrono::seconds(BACKEND_UNHEALTHY_COOLDOWN_SECS)) {
            return false;
        }
        st.unhealthy_backends.erase(it);
    }
    return true;
}

void clear_unhealthy_backends_for_test() {
    auto& st = backend_state();
    std::lock_guard<std::mutex> lock(st.mu);
    st.unhealthy_backends.clear();
}

namespace {

std::string select_backend_internal(const std::vector<std::string>& candidates,
                                    std::string_view model) {
    if (candidates.empty()) {
        return {};
    }
    if (candidates.size() == 1) {
        return candidates[0];
    }

    bool any_capped = false;
    for (const auto& c : candidates) {
        auto limit = config::effective_max_sessions(c);
        if (limit.has_value() && *limit >= config::MIN_MAX_SESSIONS) {
            any_capped = true;
            break;
        }
    }

    if (any_capped) {
        // Pass 1: First healthy candidate with spare capacity in priority order.
        for (const auto& candidate : candidates) {
            if (is_backend_healthy(candidate) &&
                has_spare_session_capacity(candidate, model)) {
                return candidate;
            }
        }

        // Pass 2: Healthy candidate with smallest waiting + active load.
        const std::string* best = nullptr;
        std::size_t best_load = 0;
        for (const auto& candidate : candidates) {
            if (!is_backend_healthy(candidate)) {
                continue;
            }
            const PoolKey key = pool_key(candidate, model);
            std::size_t waiting = 0;
            if (auto entry = find_pool_entry(key)) {
                waiting = entry->waiting();
            }
            const std::size_t active = active_worker_count(candidate, model);
            const std::size_t load = waiting + active;
            if (!best || load < best_load) {
                best = &candidate;
                best_load = load;
            }
        }
        if (best) {
            return *best;
        }
    } else {
        // Unmetered mode: round-robin among healthy candidates.
        std::vector<const std::string*> healthy;
        healthy.reserve(candidates.size());
        for (const auto& c : candidates) {
            if (is_backend_healthy(c)) {
                healthy.push_back(&c);
            }
        }
        if (!healthy.empty()) {
            const std::size_t idx = rr_unmetered().fetch_add(1, std::memory_order_relaxed) %
                                    healthy.size();
            return *healthy[idx];
        }
    }

    // Pass 3: All candidates unhealthy — fail open by picking first with spare capacity,
    // or simply the first candidate.
    for (const auto& candidate : candidates) {
        if (has_spare_session_capacity(candidate, model)) {
            return candidate;
        }
    }
    return candidates[0];
}

} // namespace

std::pair<std::string, WorkerLease> select_backend_with_lease(
    const std::vector<std::string>& candidate_urls,
    std::string_view model) {
    std::lock_guard<std::mutex> lock(selection_mutex());
    const std::string selected = select_backend_internal(candidate_urls, model);
    if (selected.empty()) {
        return {std::string{}, WorkerLease{}};
    }
    WorkerLease lease(selected, model);
    return {selected, std::move(lease)};
}

} // namespace marmel::orchestrator::pool

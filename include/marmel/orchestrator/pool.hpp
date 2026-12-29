// SPDX-License-Identifier: AGPL-3.0-only
// Process-global concurrency pool for LLM sessions: per-(backend_url, model)
// FIFO semaphores, internal reserve slots for SteerArbitrator/NoticeEval,
// multi-backend spillover & round-robin balancing, and unhealthy cooldown.
// Rust origin: src/orchestrator/pool.rs.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"

namespace marmel::orchestrator::pool {

inline constexpr std::uint64_t QUEUE_WAIT_TIMEOUT_SECS = 900;
inline constexpr std::uint64_t INTERNAL_QUEUE_WAIT_SECS = 20;
inline constexpr std::size_t INTERNAL_RESERVE_CAPACITY = 1;
inline constexpr std::uint64_t BACKEND_UNHEALTHY_COOLDOWN_SECS = 30;

using PoolKey = std::pair<std::string, std::string>;

PoolKey pool_key(std::string_view backend_url, std::string_view model);
std::chrono::seconds queue_wait_timeout() noexcept;
std::chrono::seconds internal_queue_wait() noexcept;

struct QueuePosition {
    std::size_t position = 0; // 1-based rank
    std::size_t of = 0;       // total waiting including caller
    bool operator==(const QueuePosition& o) const = default;
};

using PositionReporter = std::function<void(QueuePosition)>;

enum class PoolErrorKind {
    Cancelled,
    QueueTimeout,
    PoolClosed,
};

struct PoolError {
    PoolErrorKind kind = PoolErrorKind::Cancelled;
    std::string key;
    std::string backend;
    std::string model;
    std::size_t cap = 0;
    std::size_t waiting = 0;
    std::uint64_t waited_secs = 0;

    std::string message() const;
    bool operator==(const PoolError& o) const = default;
};

struct PoolSnapshot {
    std::size_t limit = 0;
    std::size_t available = 0;
    std::size_t waiting = 0;
    std::size_t reserve_available = 0;
    bool operator==(const PoolSnapshot& o) const = default;
};

enum class CallClass {
    Manager,
    Specialist,
    Validator,
    PromptArchitect,
    SteerArbitrator,
    NoticeEval,
};

bool is_internal_reserve_class(CallClass c) noexcept;

struct CallContext {
    CallClass call_class = CallClass::Manager;
    std::optional<agents::Agent> agent;
    std::optional<std::string> task_id;
    std::optional<std::string> worker_key;

    std::string describe() const;
    std::optional<std::pair<std::string, std::optional<std::string>>> delegation_owner() const;
};

/// Thread-local call context scope (mirroring tokio::task_local!).
std::optional<CallContext> current_call_context();

class ScopedCallContext {
public:
    explicit ScopedCallContext(CallContext ctx);
    ~ScopedCallContext();
    ScopedCallContext(const ScopedCallContext&) = delete;
    ScopedCallContext& operator=(const ScopedCallContext&) = delete;

private:
    std::optional<CallContext> prev_;
};

class PoolEntry;

class SessionPermit {
public:
    SessionPermit() = default;
    SessionPermit(std::shared_ptr<PoolEntry> entry, std::chrono::milliseconds waited);
    ~SessionPermit();
    SessionPermit(SessionPermit&& other) noexcept;
    SessionPermit& operator=(SessionPermit&& other) noexcept;
    SessionPermit(const SessionPermit&) = delete;
    SessionPermit& operator=(const SessionPermit&) = delete;

    const std::string& backend() const;
    const std::string& model() const;
    std::size_t limit() const;
    std::size_t available_permits() const;
    std::chrono::milliseconds waited() const noexcept { return waited_; }
    bool active() const noexcept { return entry_ != nullptr; }

private:
    std::shared_ptr<PoolEntry> entry_;
    std::chrono::milliseconds waited_{0};
};

class ReservePermit {
public:
    ReservePermit() = default;
    explicit ReservePermit(std::shared_ptr<PoolEntry> entry);
    ~ReservePermit();
    ReservePermit(ReservePermit&& other) noexcept;
    ReservePermit& operator=(ReservePermit&& other) noexcept;
    ReservePermit(const ReservePermit&) = delete;
    ReservePermit& operator=(const ReservePermit&) = delete;

    const PoolKey& key() const;
    std::size_t reserve_available() const;
    bool active() const noexcept { return entry_ != nullptr; }

private:
    std::shared_ptr<PoolEntry> entry_;
};

enum class ReserveOutcomeKind {
    Acquired,
    FailedOpen,
    Cancelled,
};

struct ReserveOutcome {
    ReserveOutcomeKind kind = ReserveOutcomeKind::FailedOpen;
    std::optional<ReservePermit> permit;
};

struct SlotWaitResult {
    std::optional<SessionPermit> permit;
    std::optional<PoolError> error;
    bool is_ok() const noexcept { return permit.has_value(); }
};

class PoolEntry : public std::enable_shared_from_this<PoolEntry> {
public:
    PoolEntry(PoolKey key, std::size_t limit);

    const PoolKey& key() const noexcept { return key_; }
    std::size_t limit() const noexcept { return limit_; }
    std::size_t available() const;
    std::size_t waiting() const;
    std::size_t reserve_available() const;
    PoolSnapshot snapshot() const;

    SlotWaitResult wait_for_slot(std::chrono::milliseconds timeout,
                                 const async::CancelToken* cancel = nullptr,
                                 PositionReporter reporter = nullptr);

    ReserveOutcome acquire_reserve(std::chrono::milliseconds timeout,
                                   const async::CancelToken* cancel = nullptr);

    void release_session_permit();
    void release_reserve_permit();

    struct Impl;

private:
    PoolKey key_;
    std::size_t limit_;
    std::unique_ptr<Impl> impl_;
};

std::shared_ptr<PoolEntry> entry_with_limit(std::string_view backend_url,
                                            std::string_view model,
                                            std::size_t limit);
std::shared_ptr<PoolEntry> entry_for(std::string_view backend_url, std::string_view model);
std::optional<PoolSnapshot> pool_snapshot(std::string_view backend_url, std::string_view model);
bool has_spare_session_capacity(std::string_view backend_url, std::string_view model);
std::size_t open_pool_count();
void clear_all_pools_for_test();

// Active worker leases & multi-backend health / spillover selection
std::size_t active_worker_count(std::string_view backend_url, std::string_view model);
void reset_active_workers();

class WorkerLease {
public:
    WorkerLease() = default;
    WorkerLease(std::string_view backend_url, std::string_view model);
    ~WorkerLease();
    WorkerLease(WorkerLease&& other) noexcept;
    WorkerLease& operator=(WorkerLease&& other) noexcept;
    WorkerLease(const WorkerLease&) = delete;
    WorkerLease& operator=(const WorkerLease&) = delete;

    const PoolKey& key() const noexcept { return key_; }

private:
    PoolKey key_;
    bool active_ = false;
};

void mark_backend_unhealthy(std::string_view backend_url);
void mark_backend_healthy(std::string_view backend_url);
bool is_backend_healthy(std::string_view backend_url);
void clear_unhealthy_backends_for_test();

/// Select best backend URL from priority-ordered candidate list (capacity spillover +
/// health awareness + round-robin balancing across unmetered backends) and acquire lease.
std::pair<std::string, WorkerLease> select_backend_with_lease(
    const std::vector<std::string>& candidate_urls,
    std::string_view model);

} // namespace marmel::orchestrator::pool

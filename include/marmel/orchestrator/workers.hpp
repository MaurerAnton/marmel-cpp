// SPDX-License-Identifier: AGPL-3.0-only
// Active & recently-completed specialist workers registry, context token
// tracking, RAII guards, and cooperative worker pause/resume.
// Rust origin: src/orchestrator/workers.rs + src/orchestrator/worker_pause.rs.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/orchestrator/pool.hpp"

namespace marmel::orchestrator {

struct ActiveWorkerInfo {
    std::optional<std::string> task_id;
    std::string agent_name;
    std::string prompt;
    std::chrono::steady_clock::time_point started_at;
    std::uint64_t started_wall_ms = 0;
    std::size_t context_tokens = 0;
    std::size_t implementation_turns = 0;
    std::size_t validation_rounds = 0;
    std::optional<std::string> latest_validator_feedback;
    std::string status;
    std::optional<async::CancelToken> cancel_token;
};

struct CompletedWorkerInfo {
    std::optional<std::string> task_id;
    std::string agent_name;
    std::string prompt;
    std::chrono::steady_clock::time_point started_at;
    std::uint64_t started_wall_ms = 0;
    std::chrono::steady_clock::time_point completed_at;
    std::uint64_t completed_wall_ms = 0;
    std::chrono::milliseconds duration{0};
    std::size_t implementation_turns = 0;
    std::size_t validation_rounds = 0;
    std::optional<std::string> latest_validator_feedback;
    std::string status;
};

struct WorkerEntry {
    std::string key;
    ActiveWorkerInfo info;
    std::size_t last_tokens = 0;
    bool is_active = false;
    std::optional<std::uint64_t> completed_seq;
    std::optional<std::chrono::steady_clock::time_point> completed_at;
    std::optional<std::uint64_t> completed_wall_ms;
    std::uint64_t worker_id_seq_value = 0;
    std::optional<pool::QueuePosition> queue_position;
    bool paused = false;
};

/// RAII guard for a live worker registration. Reference-counted per key when
/// OrchestratorManager and specialist runner share the same CancelToken.
class ActiveWorkerGuard {
public:
    ActiveWorkerGuard() = default;
    explicit ActiveWorkerGuard(std::string key);
    ~ActiveWorkerGuard();
    ActiveWorkerGuard(ActiveWorkerGuard&& other) noexcept;
    ActiveWorkerGuard& operator=(ActiveWorkerGuard&& other) noexcept;
    ActiveWorkerGuard(const ActiveWorkerGuard&) = delete;
    ActiveWorkerGuard& operator=(const ActiveWorkerGuard&) = delete;

    const std::string& key() const noexcept { return key_; }
    void set_final_status(std::string status);

private:
    std::string key_;
    std::optional<std::string> final_status_;
};

ActiveWorkerGuard register_active_worker_with_token(std::string_view agent_name,
                                                    std::optional<std::string_view> task_id,
                                                    std::string_view prompt,
                                                    async::CancelToken cancel_token);

void update_active_worker_context(std::string_view key, std::size_t tokens);
void update_active_worker_status(std::string_view key, std::string_view status);
void increment_worker_implementation_turns(std::string_view key);
void record_worker_validation_round(std::string_view key, std::optional<std::string_view> feedback);
void set_worker_queue_position(std::string_view agent_name,
                               std::optional<std::string_view> task_id,
                               std::optional<pool::QueuePosition> position);
void set_active_worker_queue_position(std::string_view key,
                                      std::optional<pool::QueuePosition> position);

bool has_active_workers();
std::vector<WorkerEntry> list_all_workers();
std::vector<WorkerEntry> list_active_workers();
std::optional<WorkerEntry> get_worker_entry(std::string_view key);
std::size_t get_active_worker_tokens(std::string_view key);
std::vector<std::string> active_worker_keys_for_token(const async::CancelToken& token);
bool with_live_worker(std::string_view key, const std::function<void()>& fn);

bool cancel_worker(std::string_view key_or_task_id);
bool cancel_active_worker(std::optional<std::string_view> target_agent,
                          std::optional<std::string_view> target_task_id);
void cancel_all_active_workers();
std::size_t insert_restored_worker(WorkerEntry entry);
std::size_t enforce_completed_ring_cap();
std::optional<WorkerEntry> retire_worker_entry(std::string_view key);
std::optional<std::uint64_t> retire_restored_worker(std::string_view key);
void seed_worker_id_floor(std::uint64_t floor);
std::uint64_t worker_id_floor();
void seed_completed_seq_floor(std::uint64_t floor);
std::uint64_t completed_seq_floor();
void clear_all_workers_for_test();

namespace worker_pause {

std::optional<std::string> set_paused(std::string_view worker_key, bool paused);
bool is_paused(std::string_view worker_key);
std::optional<std::string> paused_key_for_token(const async::CancelToken& token);
void clear(std::string_view worker_key);
bool wait(std::string_view worker_key, const async::CancelToken& token);
bool wait_for_current_worker();

} // namespace worker_pause

} // namespace marmel::orchestrator

// SPDX-License-Identifier: AGPL-3.0-only
// Concurrency, cancellation, channel, broadcast bus, UUID, time, and logging
// primitives shared across marmel-cpp subsystems.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace marmel::async {

/// Hierarchical cooperative cancellation token (mirroring tokio_util::sync::CancellationToken).
class CancelToken {
public:
    CancelToken();

    CancelToken child_token() const;
    void cancel() const;
    bool is_cancelled() const;
    bool is_same_token(const CancelToken& other) const noexcept { return state_ == other.state_; }

    /// Block until cancelled or timeout expires. Returns true if cancelled.
    bool wait_for(std::chrono::milliseconds timeout) const;
    void wait() const;

    /// Register a callback invoked immediately if already cancelled, or upon cancellation.
    void on_cancel(std::function<void()> cb) const;

private:
    struct State {
        std::atomic<bool> cancelled{false};
        mutable std::mutex mu;
        mutable std::condition_variable cv;
        std::vector<std::weak_ptr<State>> children;
        std::vector<std::function<void()>> callbacks;
    };
    explicit CancelToken(std::shared_ptr<State> state) : state_(std::move(state)) {}
    std::shared_ptr<State> state_;
};

/// Counting semaphore with cancellation and timeout support.
class Semaphore {
public:
    explicit Semaphore(std::size_t permits);

    bool try_acquire();
    /// Acquire a permit, waiting up to timeout (or indefinitely if nullopt).
    /// Returns false on timeout or cancellation.
    bool acquire(std::optional<std::chrono::milliseconds> timeout = std::nullopt,
                 const CancelToken* cancel = nullptr);
    void release(std::size_t count = 1);
    std::size_t available_permits() const;

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::size_t permits_;
};

/// Thread-safe unbounded MPSC / MPMC queue with close and cancellation semantics.
template <typename T>
class Channel {
public:
    bool send(T value) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_) return false;
            queue_.push_back(std::move(value));
        }
        cv_.notify_one();
        return true;
    }

    std::optional<T> try_recv() {
        std::lock_guard<std::mutex> lock(mu_);
        if (queue_.empty()) return std::nullopt;
        T v = std::move(queue_.front());
        queue_.pop_front();
        return v;
    }

    std::optional<T> recv(std::optional<std::chrono::milliseconds> timeout = std::nullopt,
                          const CancelToken* cancel = nullptr) {
        std::unique_lock<std::mutex> lock(mu_);
        auto ready = [&] {
            return !queue_.empty() || closed_ || (cancel && cancel->is_cancelled());
        };
        if (timeout.has_value()) {
            cv_.wait_for(lock, *timeout, ready);
        } else {
            cv_.wait(lock, ready);
        }
        if (queue_.empty()) return std::nullopt;
        T v = std::move(queue_.front());
        queue_.pop_front();
        return v;
    }

    std::vector<T> drain() {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<T> out;
        out.reserve(queue_.size());
        while (!queue_.empty()) {
            out.push_back(std::move(queue_.front()));
            queue_.pop_front();
        }
        return out;
    }

    void close() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    bool is_closed() const {
        std::lock_guard<std::mutex> lock(mu_);
        return closed_;
    }

    std::size_t len() const {
        std::lock_guard<std::mutex> lock(mu_);
        return queue_.size();
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<T> queue_;
    bool closed_ = false;
};

/// Multi-subscriber broadcast channel (mirroring tokio::sync::broadcast).
template <typename T>
class BroadcastChannel {
public:
    explicit BroadcastChannel(std::size_t capacity = 1024) : capacity_(capacity > 0 ? capacity : 1) {}

    struct Receiver {
        std::shared_ptr<Channel<T>> ch;
        std::uint64_t id = 0;
        std::optional<T> try_recv() { return ch ? ch->try_recv() : std::nullopt; }
        std::optional<T> recv(std::optional<std::chrono::milliseconds> timeout = std::nullopt,
                              const CancelToken* cancel = nullptr) {
            return ch ? ch->recv(timeout, cancel) : std::nullopt;
        }
        std::vector<T> drain() { return ch ? ch->drain() : std::vector<T>{}; }
    };

    Receiver subscribe() {
        std::lock_guard<std::mutex> lock(mu_);
        auto ch = std::make_shared<Channel<T>>();
        std::uint64_t id = ++next_id_;
        subs_.push_back({id, ch});
        return Receiver{ch, id};
    }

    void unsubscribe(std::uint64_t id) {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto it = subs_.begin(); it != subs_.end(); ++it) {
            if (it->first == id) {
                it->second->close();
                subs_.erase(it);
                break;
            }
        }
    }

    std::size_t send(const T& value) {
        std::vector<std::shared_ptr<Channel<T>>> targets;
        {
            std::lock_guard<std::mutex> lock(mu_);
            targets.reserve(subs_.size());
            for (auto it = subs_.begin(); it != subs_.end();) {
                if (auto sp = it->second; sp && !sp->is_closed()) {
                    targets.push_back(sp);
                    ++it;
                } else {
                    it = subs_.erase(it);
                }
            }
        }
        std::size_t sent = 0;
        for (auto& ch : targets) {
            if (ch->len() >= capacity_) {
                (void)ch->try_recv(); // drop oldest when lagged
            }
            if (ch->send(value)) ++sent;
        }
        return sent;
    }

    std::size_t receiver_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return subs_.size();
    }

private:
    std::size_t capacity_;
    mutable std::mutex mu_;
    std::uint64_t next_id_ = 0;
    std::vector<std::pair<std::uint64_t, std::shared_ptr<Channel<T>>>> subs_;
};

/// Generate a random RFC 4122 UUIDv4 string (lowercase hex with hyphens).
std::string generate_uuid_v4();

/// Format current UTC wall clock as RFC 3339 / ISO-8601 (e.g. 2026-12-29T04:10:00.123Z).
std::string utc_now_rfc3339();

/// Format a Unix epoch milliseconds timestamp as RFC 3339 UTC string.
std::string format_epoch_ms_rfc3339(std::uint64_t epoch_ms);

/// Current Unix epoch time in milliseconds.
std::uint64_t epoch_now_ms();

/// Current monotonic milliseconds counter.
std::uint64_t monotonic_now_ms();

/// Structured file/stderr logger (mirroring tracing::debug/info/warn/error).
enum class LogLevel { Trace, Debug, Info, Warn, Error };

void set_log_level(LogLevel level);
LogLevel get_log_level();
void set_log_file(const std::string& path);
void log_message(LogLevel level, std::string_view target, std::string_view message);

inline void log_trace(std::string_view target, std::string_view msg) { log_message(LogLevel::Trace, target, msg); }
inline void log_debug(std::string_view target, std::string_view msg) { log_message(LogLevel::Debug, target, msg); }
inline void log_info(std::string_view target, std::string_view msg) { log_message(LogLevel::Info, target, msg); }
inline void log_warn(std::string_view target, std::string_view msg) { log_message(LogLevel::Warn, target, msg); }
inline void log_error(std::string_view target, std::string_view msg) { log_message(LogLevel::Error, target, msg); }

} // namespace marmel::async

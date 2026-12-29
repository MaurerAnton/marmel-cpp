// SPDX-License-Identifier: AGPL-3.0-only
// Hierarchical cooperative cancellation token, counting semaphore, UUIDv4,
// RFC 3339 timestamps, and structured thread-safe logger.

#include "marmel/async_util.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>
#include <random>

namespace marmel::async {

CancelToken::CancelToken() : state_(std::make_shared<State>()) {}

CancelToken CancelToken::child_token() const {
    auto child = std::make_shared<State>();
    std::lock_guard<std::mutex> lock(state_->mu);
    if (state_->cancelled.load(std::memory_order_acquire)) {
        child->cancelled.store(true, std::memory_order_release);
    } else {
        state_->children.push_back(child);
    }
    return CancelToken(std::move(child));
}

void CancelToken::cancel() const {
    std::vector<std::shared_ptr<State>> live_children;
    std::vector<std::function<void()>> cbs;
    {
        std::lock_guard<std::mutex> lock(state_->mu);
        if (state_->cancelled.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        for (const auto& wk : state_->children) {
            if (auto sp = wk.lock()) {
                live_children.push_back(std::move(sp));
            }
        }
        state_->children.clear();
        cbs.swap(state_->callbacks);
    }
    state_->cv.notify_all();
    for (auto& cb : cbs) {
        if (cb) cb();
    }
    for (auto& ch : live_children) {
        CancelToken(std::move(ch)).cancel();
    }
}

bool CancelToken::is_cancelled() const {
    return state_->cancelled.load(std::memory_order_acquire);
}

bool CancelToken::wait_for(std::chrono::milliseconds timeout) const {
    if (is_cancelled()) return true;
    std::unique_lock<std::mutex> lock(state_->mu);
    return state_->cv.wait_for(lock, timeout, [this] {
        return state_->cancelled.load(std::memory_order_acquire);
    });
}

void CancelToken::wait() const {
    if (is_cancelled()) return;
    std::unique_lock<std::mutex> lock(state_->mu);
    state_->cv.wait(lock, [this] {
        return state_->cancelled.load(std::memory_order_acquire);
    });
}

void CancelToken::on_cancel(std::function<void()> cb) const {
    if (!cb) return;
    bool already = false;
    {
        std::lock_guard<std::mutex> lock(state_->mu);
        if (state_->cancelled.load(std::memory_order_acquire)) {
            already = true;
        } else {
            state_->callbacks.push_back(std::move(cb));
            return;
        }
    }
    if (already) {
        cb();
    }
}

Semaphore::Semaphore(std::size_t permits) : permits_(permits) {}

bool Semaphore::try_acquire() {
    std::lock_guard<std::mutex> lock(mu_);
    if (permits_ == 0) return false;
    --permits_;
    return true;
}

bool Semaphore::acquire(std::optional<std::chrono::milliseconds> timeout,
                        const CancelToken* cancel) {
    if (cancel && cancel->is_cancelled()) return false;
    auto deadline = timeout.has_value()
                        ? std::optional<std::chrono::steady_clock::time_point>(
                              std::chrono::steady_clock::now() + *timeout)
                        : std::nullopt;
    std::unique_lock<std::mutex> lock(mu_);
    while (permits_ == 0) {
        if (cancel && cancel->is_cancelled()) return false;
        if (deadline.has_value()) {
            auto now = std::chrono::steady_clock::now();
            if (now >= *deadline) return false;
            auto step = std::min(std::chrono::milliseconds(25),
                                 std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now));
            if (step.count() <= 0) step = std::chrono::milliseconds(1);
            cv_.wait_for(lock, step);
        } else if (cancel) {
            cv_.wait_for(lock, std::chrono::milliseconds(25));
        } else {
            cv_.wait(lock);
        }
    }
    if (cancel && cancel->is_cancelled()) return false;
    --permits_;
    return true;
}

void Semaphore::release(std::size_t count) {
    if (count == 0) return;
    {
        std::lock_guard<std::mutex> lock(mu_);
        permits_ += count;
    }
    if (count == 1) {
        cv_.notify_one();
    } else {
        cv_.notify_all();
    }
}

std::size_t Semaphore::available_permits() const {
    std::lock_guard<std::mutex> lock(mu_);
    return permits_;
}

std::string generate_uuid_v4() {
    thread_local std::mt19937_64 rng([] {
        std::random_device rd;
        std::seed_seq seq{rd(), rd(), rd(), rd(),
                          static_cast<unsigned>(std::chrono::steady_clock::now().time_since_epoch().count())};
        return std::mt19937_64(seq);
    }());
    std::uint64_t a = rng();
    std::uint64_t b = rng();
    // Set version 4 and RFC 4122 variant bits
    a = (a & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
    b = (b & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;

    char buf[40];
    std::snprintf(buf, sizeof(buf),
                  "%08x-%04x-%04x-%04x-%012llx",
                  static_cast<unsigned>((a >> 32) & 0xFFFFFFFFu),
                  static_cast<unsigned>((a >> 16) & 0xFFFFu),
                  static_cast<unsigned>(a & 0xFFFFu),
                  static_cast<unsigned>((b >> 48) & 0xFFFFu),
                  static_cast<unsigned long long>(b & 0x0000FFFFFFFFFFFFULL));
    return std::string(buf);
}

std::string format_epoch_ms_rfc3339(std::uint64_t epoch_ms) {
    std::time_t secs = static_cast<std::time_t>(epoch_ms / 1000ULL);
    unsigned ms = static_cast<unsigned>(epoch_ms % 1000ULL);
    std::tm utc_tm{};
    gmtime_r(&secs, &utc_tm);
    char buf[48];
    std::snprintf(buf, sizeof(buf),
                  "%04d-%02d-%02dT%02d:%02d:%02d.%03uZ",
                  utc_tm.tm_year + 1900,
                  utc_tm.tm_mon + 1,
                  utc_tm.tm_mday,
                  utc_tm.tm_hour,
                  utc_tm.tm_min,
                  utc_tm.tm_sec,
                  ms);
    return std::string(buf);
}

std::uint64_t epoch_now_ms() {
    auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

std::string utc_now_rfc3339() {
    return format_epoch_ms_rfc3339(epoch_now_ms());
}

std::uint64_t monotonic_now_ms() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

namespace {

struct LogState {
    std::mutex mu;
    LogLevel level = LogLevel::Warn;
    std::string file_path;
};

LogState& log_state() {
    static LogState st;
    return st;
}

const char* level_str(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Trace: return "TRACE";
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info: return "INFO";
        case LogLevel::Warn: return "WARN";
        case LogLevel::Error: return "ERROR";
    }
    return "INFO";
}

} // namespace

void set_log_level(LogLevel level) {
    std::lock_guard<std::mutex> lock(log_state().mu);
    log_state().level = level;
}

LogLevel get_log_level() {
    std::lock_guard<std::mutex> lock(log_state().mu);
    return log_state().level;
}

void set_log_file(const std::string& path) {
    std::lock_guard<std::mutex> lock(log_state().mu);
    log_state().file_path = path;
}

void log_message(LogLevel level, std::string_view target, std::string_view message) {
    auto& st = log_state();
    std::lock_guard<std::mutex> lock(st.mu);
    if (static_cast<int>(level) < static_cast<int>(st.level)) {
        return;
    }
    std::string line = utc_now_rfc3339() + " [" + level_str(level) + "] " +
                       std::string(target) + ": " + std::string(message) + "\n";
    if (!st.file_path.empty()) {
        std::ofstream ofs(st.file_path, std::ios::app);
        if (ofs) {
            ofs << line;
            return;
        }
    }
    if (level == LogLevel::Error) {
        std::cerr << line;
    }
}

} // namespace marmel::async

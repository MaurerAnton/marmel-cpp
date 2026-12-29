// SPDX-License-Identifier: AGPL-3.0-only
// PTY shell execution with process-group isolation, bounded 256 KiB UTF-8-safe
// interactive PTY ring buffer, child reaping + deferred reap queue, and
// fail-closed sandbox decision contract.
// Rust origin: src/harness/pty.rs.

#include "marmel/harness/pty.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/harness/fs.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/harness/sandbox.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <util.h>
#else
#include <pty.h>
#endif
#endif

namespace marmel::harness::pty {

namespace {

inline constexpr std::chrono::milliseconds PTY_REAP_POLL_INTERVAL{5};
inline constexpr std::size_t DEFERRED_REAP_QUEUE_CAP = 64;
inline constexpr std::chrono::seconds INTERACTIVE_IDLE_TIMEOUT{300};

std::atomic<bool> g_sandbox_reentry_supported{false};

bool is_utf8_lead_byte(unsigned char byte) noexcept {
    return (byte & 0xC0U) != 0x80U;
}

std::optional<std::filesystem::path> resolved_exe_path() {
#ifdef __linux__
    std::vector<char> buf(4096);
    ssize_t n = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
    if (n <= 0) {
        return std::nullopt;
    }
    buf[static_cast<std::size_t>(n)] = '\0';
    std::filesystem::path exe(buf.data());
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(exe, ec);
    return ec ? exe : canonical;
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    (void)::_NSGetExecutablePath(nullptr, &size);
    if (size == 0) {
        return std::nullopt;
    }
    std::vector<char> buf(size + 1, '\0');
    if (::_NSGetExecutablePath(buf.data(), &size) != 0) {
        return std::nullopt;
    }
    std::filesystem::path exe(buf.data());
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(exe, ec);
    return ec ? exe : canonical;
#else
    return std::nullopt;
#endif
}

SandboxDecision sandbox_decision_for_current_process() {
    SandboxInputs inputs;
    inputs.backend_supported = sandbox::backend_supports_current_platform();
    inputs.test_harness_exe = !is_sandbox_reentry_supported();
    inputs.resolved_exe = resolved_exe_path();
    inputs.opt_out = config::sandbox_opt_out(sandbox::opt_out_from_env());
    SandboxDecision decision = should_apply_sandbox(inputs);
    log_sandbox_decision(decision);
    return decision;
}

std::optional<std::string> extra_readonly_paths_env_value() {
    auto cfg = config::get_active();
    if (!cfg.has_value()) {
        return std::nullopt;
    }
    return sandbox::extra_readonly_paths_to_env(cfg->sandbox_extra_readonly_paths);
}

struct SpawnSpec {
    std::string program;
    std::vector<std::string> argv;
    std::optional<std::string> extra_ro_env;
    bool clear_extra_ro_env = true;
};

std::optional<SpawnSpec> build_spawn_spec(std::string_view command,
                                          const std::filesystem::path& cwd,
                                          ToolError* err_out) {
    SandboxDecision decision = sandbox_decision_for_current_process();

    std::string wrapped =
        "stty -echo 2>/dev/null || true; ulimit -f " + std::string(ULIMIT_FILE_BLOCKS) +
        " 2>/dev/null || ulimit -f " + std::string(ULIMIT_FILE_BLOCKS_FALLBACK) +
        " 2>/dev/null; " + std::string(command);

    SpawnSpec spec;
    if (decision.kind == SandboxDecisionKind::Apply && decision.resolved_exe.has_value()) {
        spec.program = decision.resolved_exe->string();
        spec.argv = {
            spec.program,
            std::string(SANDBOX_EXEC_ARG),
            cwd.string(),
            wrapped,
        };
        auto configured = extra_readonly_paths_env_value();
        if (configured.has_value()) {
            spec.extra_ro_env = std::move(configured);
            spec.clear_extra_ro_env = false;
        } else {
            spec.clear_extra_ro_env = true;
        }
        return spec;
    }

    if (decision.kind == SandboxDecisionKind::Skip) {
        spec.program = "/bin/sh";
        spec.argv = {"sh", "-c", wrapped};
        spec.clear_extra_ro_env = true;
        return spec;
    }

    if (err_out) {
        *err_out = ToolError::execution(
            "refusing to run `" + std::string(command) + "` unsandboxed: the sandbox re-entry (" +
            std::string(SANDBOX_EXEC_ARG) +
            ") needs a resolved executable path, but current_exe() is unavailable on this host. "
            "Run `marmel` from a resolvable path, or opt out explicitly with " +
            std::string(SANDBOX_OPTOUT_ENV) + "=1.");
    }
    return std::nullopt;
}

#ifndef _WIN32

struct ChildReaper {
    pid_t pid = -1;
    std::optional<int> exit_code;
    bool reaped = false;

    ChildReaper() = default;
    explicit ChildReaper(pid_t p) : pid(p), reaped(p <= 0) {}

    bool is_reaped() const noexcept { return reaped; }
    std::optional<int> exit_status() const noexcept { return exit_code; }

    static int decode_wait_status(int status) noexcept {
        if (WIFEXITED(status)) {
            return WEXITSTATUS(status);
        }
        if (WIFSIGNALED(status)) {
            return 128 + WTERMSIG(status);
        }
        return -1;
    }

    std::optional<int> reap_if_exited() {
        if (reaped || pid <= 0) {
            return exit_code;
        }
        int status = 0;
        pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            reaped = true;
            exit_code = decode_wait_status(status);
            return exit_code;
        }
        if (w < 0 && errno == ECHILD) {
            reaped = true;
        }
        return std::nullopt;
    }

    bool kill_and_reap(std::chrono::milliseconds grace, bool wait_after_grace) {
        if (reaped || pid <= 0) {
            return true;
        }
        (void)kill_process_group(static_cast<int>(pid));
        (void)::kill(pid, SIGKILL);

        const auto deadline = std::chrono::steady_clock::now() + grace;
        for (;;) {
            if (reap_if_exited().has_value() || reaped) {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                break;
            }
            std::this_thread::sleep_for(PTY_REAP_POLL_INTERVAL);
        }

        if (!wait_after_grace) {
            return false;
        }

        int status = 0;
        for (;;) {
            pid_t w = ::waitpid(pid, &status, 0);
            if (w == pid) {
                reaped = true;
                exit_code = decode_wait_status(status);
                return true;
            }
            if (w < 0 && errno == EINTR) {
                continue;
            }
            reaped = true;
            return true;
        }
    }
};

class DeferredReapQueue {
public:
    void push(pid_t pid) {
        if (pid <= 0) {
            return;
        }
        int status = 0;
        pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno == ECHILD)) {
            return;
        }
        drain();
        if (pids_.size() >= DEFERRED_REAP_QUEUE_CAP) {
            pids_.pop_front();
            async::log_warn("pty",
                            "pty deferred-reap queue overfull (64 entries); retired an unreaped child handle");
        }
        pids_.push_back(pid);
    }

    std::size_t drain() {
        std::size_t reaped = 0;
        std::deque<pid_t> remaining;
        for (pid_t pid : pids_) {
            int status = 0;
            pid_t w = ::waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                ++reaped;
            } else if (w == 0) {
                remaining.push_back(pid);
            }
        }
        pids_ = std::move(remaining);
        return reaped;
    }

private:
    std::deque<pid_t> pids_;
};

bool set_cloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD);
    if (flags < 0) {
        return false;
    }
    return ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

struct SpawnedPty {
    int master_fd = -1;
    pid_t pid = -1;
};

std::optional<SpawnedPty> spawn_pty_child(const SpawnSpec& spec,
                                          const std::filesystem::path& cwd,
                                          std::uint16_t rows,
                                          std::uint16_t cols,
                                          ToolError* err_out) {
    int master_fd = -1;
    int slave_fd = -1;
    struct winsize ws{};
    ws.ws_row = rows > 0 ? rows : 24;
    ws.ws_col = cols > 0 ? cols : 80;

    if (::openpty(&master_fd, &slave_fd, nullptr, nullptr, &ws) < 0) {
        int err = errno;
        if (err_out) {
            *err_out = ToolError::execution("Failed to allocate PTY: " +
                                            std::string(std::strerror(err)));
        }
        return std::nullopt;
    }
    (void)set_cloexec(master_fd);
    (void)set_cloexec(slave_fd);

    // Prepare execve-safe null-terminated argv BEFORE fork (no heap allocations in child).
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(spec.argv.size() + 1);
    for (const auto& arg : spec.argv) {
        argv_ptrs.push_back(const_cast<char*>(arg.c_str()));
    }
    argv_ptrs.push_back(nullptr);

    const std::string cwd_str = cwd.string();
    const std::string env_key(sandbox::SANDBOX_EXTRA_RO_PATHS_ENV);
    const std::string env_val = spec.extra_ro_env.value_or("");
    const bool set_extra_env = spec.extra_ro_env.has_value();
    const bool clear_extra_env = spec.clear_extra_ro_env;

    pid_t pid = ::fork();
    if (pid < 0) {
        int err = errno;
        ::close(master_fd);
        ::close(slave_fd);
        if (err_out) {
            *err_out = ToolError::execution("Failed to fork PTY child: " +
                                            std::string(std::strerror(err)));
        }
        return std::nullopt;
    }

    if (pid == 0) {
        ::close(master_fd);

        // Start a new session so the child becomes its own process-group leader.
        (void)::setsid();
#ifdef TIOCSCTTY
        (void)::ioctl(slave_fd, TIOCSCTTY, 0);
#endif
        (void)::dup2(slave_fd, STDIN_FILENO);
        (void)::dup2(slave_fd, STDOUT_FILENO);
        (void)::dup2(slave_fd, STDERR_FILENO);
        if (slave_fd > STDERR_FILENO) {
            ::close(slave_fd);
        }

        // Restore default signal handlers for the child process.
        (void)::signal(SIGINT, SIG_DFL);
        (void)::signal(SIGQUIT, SIG_DFL);
        (void)::signal(SIGPIPE, SIG_DFL);
        (void)::signal(SIGTERM, SIG_DFL);
        (void)::signal(SIGHUP, SIG_DFL);

        if (!cwd_str.empty()) {
            if (::chdir(cwd_str.c_str()) != 0) {
                // Best-effort chdir in child; exec proceeds in inherited cwd if unavailable.
            }
        }

        if (set_extra_env) {
            (void)::setenv(env_key.c_str(), env_val.c_str(), 1);
        } else if (clear_extra_env) {
            (void)::unsetenv(env_key.c_str());
        }

        ::execvp(spec.program.c_str(), argv_ptrs.data());
        ::_exit(127);
    }

    ::close(slave_fd);
    return SpawnedPty{master_fd, pid};
}

bool write_all_fd(int fd, std::string_view data, std::string* err_out) {
    const char* ptr = data.data();
    std::size_t rem = data.size();
    while (rem > 0) {
        ssize_t n = ::write(fd, ptr, rem);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (err_out) {
                *err_out = std::strerror(errno);
            }
            return false;
        }
        ptr += n;
        rem -= static_cast<std::size_t>(n);
    }
    return true;
}

struct InteractiveSession {
    std::string id;
    pid_t pid = -1;
    int master_fd = -1;
    std::mutex write_mu;
    std::shared_ptr<std::mutex> buf_mu;
    std::shared_ptr<SharedBuffer> buffer;
    std::shared_ptr<std::atomic<bool>> is_alive;
    std::shared_ptr<std::atomic<std::int64_t>> last_activity_ms;
    std::thread reader_thread;
    ChildReaper reaper;
    std::shared_ptr<std::mutex> deferred_mu;
    std::shared_ptr<DeferredReapQueue> deferred;

    static std::int64_t now_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    void touch_activity() {
        last_activity_ms->store(now_ms(), std::memory_order_relaxed);
    }

    void shutdown_and_reap() {
        bool reaped_ok = reaper.kill_and_reap(PTY_REAP_GRACE_INTERACTIVE, false);
        if (!reaped_ok && pid > 0 && deferred && deferred_mu) {
            std::lock_guard<std::mutex> lk(*deferred_mu);
            deferred->push(pid);
            reaper.reaped = true;
        }
        if (master_fd >= 0) {
            int fd = std::exchange(master_fd, -1);
            ::close(fd);
        }
        if (reader_thread.joinable()) {
            reader_thread.join();
        }
    }

    ~InteractiveSession() {
        shutdown_and_reap();
    }
};

class PtyManager {
public:
    PtyManager()
        : deferred_mu_(std::make_shared<std::mutex>()),
          deferred_(std::make_shared<DeferredReapQueue>()) {}

    ~PtyManager() {
        kill_all();
    }

    std::string allocate_next_id() {
        return std::to_string(next_id_.fetch_add(1, std::memory_order_relaxed));
    }

    void reap_idle_and_deferred() {
        const auto now = InteractiveSession::now_ms();
        const std::int64_t timeout_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(INTERACTIVE_IDLE_TIMEOUT).count();
        std::vector<std::unique_ptr<InteractiveSession>> evicted;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto it = sessions_.begin(); it != sessions_.end();) {
                (void)it->second->reaper.reap_if_exited();
                auto idle_ms = now - it->second->last_activity_ms->load(std::memory_order_relaxed);
                if (idle_ms > timeout_ms) {
                    async::log_warn("pty", "PTY session '" + it->first +
                                               "' timed out after 300s of inactivity. Reaping.");
                    evicted.push_back(std::move(it->second));
                    it = sessions_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        evicted.clear();
        {
            std::lock_guard<std::mutex> lk(*deferred_mu_);
            (void)deferred_->drain();
        }
    }

    std::optional<std::string> spawn(std::string_view id,
                                     std::string_view command_str,
                                     const std::filesystem::path& cwd,
                                     std::uint16_t rows,
                                     std::uint16_t cols,
                                     ToolError* err_out) {
        reap_idle_and_deferred();
        std::string key(text_util::trim(id));
        (void)close(key);

        auto spec = build_spawn_spec(command_str, cwd, err_out);
        if (!spec.has_value()) {
            return std::nullopt;
        }
        auto spawned = spawn_pty_child(*spec, cwd, rows, cols, err_out);
        if (!spawned.has_value()) {
            return std::nullopt;
        }

        auto session = std::make_unique<InteractiveSession>();
        session->id = key;
        session->pid = spawned->pid;
        session->master_fd = spawned->master_fd;
        session->buf_mu = std::make_shared<std::mutex>();
        session->buffer = std::make_shared<SharedBuffer>();
        session->is_alive = std::make_shared<std::atomic<bool>>(true);
        session->last_activity_ms =
            std::make_shared<std::atomic<std::int64_t>>(InteractiveSession::now_ms());
        session->reaper = ChildReaper(spawned->pid);
        session->deferred_mu = deferred_mu_;
        session->deferred = deferred_;

        int read_fd = ::dup(spawned->master_fd);
        if (read_fd < 0) {
            int err = errno;
            if (err_out) {
                *err_out = ToolError::execution("Failed to duplicate PTY master fd: " +
                                                std::string(std::strerror(err)));
            }
            return std::nullopt;
        }
        (void)set_cloexec(read_fd);

        auto buf_mu = session->buf_mu;
        auto buf = session->buffer;
        auto alive = session->is_alive;
        auto last_act = session->last_activity_ms;

        session->reader_thread = std::thread([read_fd, buf_mu, buf, alive, last_act]() {
            std::array<char, 4096> tmp{};
            for (;;) {
                struct pollfd pfd{};
                pfd.fd = read_fd;
                pfd.events = POLLIN;
                int pr = ::poll(&pfd, 1, 200);
                if (pr < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    break;
                }
                if (pr == 0) {
                    if (!alive->load(std::memory_order_relaxed)) {
                        break;
                    }
                    continue;
                }
                if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
                    ssize_t n = ::read(read_fd, tmp.data(), tmp.size());
                    if (n > 0) {
                        std::lock_guard<std::mutex> lk(*buf_mu);
                        buf->push(std::string_view(tmp.data(), static_cast<std::size_t>(n)));
                        last_act->store(InteractiveSession::now_ms(), std::memory_order_relaxed);
                    } else if (n < 0 && errno == EINTR) {
                        continue;
                    } else {
                        break;
                    }
                }
            }
            ::close(read_fd);
            {
                std::lock_guard<std::mutex> lk(*buf_mu);
                buf->eof = true;
            }
            alive->store(false, std::memory_order_relaxed);
        });

        {
            std::lock_guard<std::mutex> lk(mu_);
            sessions_.emplace(key, std::move(session));
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(150));

        std::string initial_output;
        {
            std::lock_guard<std::mutex> lk(*buf_mu);
            std::uint64_t dropped = 0;
            std::string raw = buf->read_unread(&dropped);
            initial_output = sanitize_terminal_output(raw);
            if (dropped > 0) {
                initial_output = truncation_notice(dropped) + initial_output;
            }
        }
        return initial_output;
    }

    std::optional<std::pair<std::string, bool>> write(std::string_view id,
                                                      std::string_view input,
                                                      std::uint64_t wait_ms,
                                                      ToolError* err_out) {
        std::string key(text_util::trim(id));
        std::shared_ptr<std::mutex> buf_mu;
        std::shared_ptr<SharedBuffer> buf;
        std::shared_ptr<std::atomic<bool>> alive;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = sessions_.find(key);
            if (it == sessions_.end()) {
                if (err_out) {
                    *err_out = ToolError::execution(
                        "PTY session '" + std::string(id) +
                        "' not found or was terminated. Please call pty_spawn to start a new terminal session.");
                }
                return std::nullopt;
            }
            auto& sess = *it->second;
            {
                std::lock_guard<std::mutex> wlk(sess.write_mu);
                std::string werr;
                if (sess.master_fd < 0 || !write_all_fd(sess.master_fd, input, &werr)) {
                    if (err_out) {
                        *err_out = ToolError::execution("Failed to write to PTY: " + werr);
                    }
                    return std::nullopt;
                }
            }
            sess.touch_activity();
            buf_mu = sess.buf_mu;
            buf = sess.buffer;
            alive = sess.is_alive;
        }

        const std::uint64_t sleep_ms = wait_ms > 0 ? wait_ms : 150;
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));

        std::lock_guard<std::mutex> lk(*buf_mu);
        std::uint64_t dropped = 0;
        std::string raw = buf->read_unread(&dropped);
        std::string text = sanitize_terminal_output(raw);
        if (dropped > 0) {
            text = truncation_notice(dropped) + text;
        }
        return std::make_pair(std::move(text), alive->load(std::memory_order_relaxed));
    }

    std::optional<std::pair<std::string, bool>> read(std::string_view id,
                                                     std::uint64_t wait_ms,
                                                     ToolError* err_out) {
        std::string key(text_util::trim(id));
        std::shared_ptr<std::mutex> buf_mu;
        std::shared_ptr<SharedBuffer> buf;
        std::shared_ptr<std::atomic<bool>> alive;
        std::shared_ptr<std::atomic<std::int64_t>> last_act;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = sessions_.find(key);
            if (it == sessions_.end()) {
                if (err_out) {
                    *err_out = ToolError::execution(
                        "PTY session '" + std::string(id) +
                        "' not found or was terminated. Please call pty_spawn to start a new terminal session.");
                }
                return std::nullopt;
            }
            buf_mu = it->second->buf_mu;
            buf = it->second->buffer;
            alive = it->second->is_alive;
            last_act = it->second->last_activity_ms;
        }

        if (wait_ms > 0) {
            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
            while (std::chrono::steady_clock::now() < deadline) {
                if (orchestrator::is_current_or_global_cancelled()) {
                    if (err_out) {
                        *err_out = ToolError::execution("PTY read aborted by cancellation signal");
                    }
                    return std::nullopt;
                }
                auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now());
                auto step = std::min(rem, std::chrono::milliseconds(50));
                if (step.count() > 0) {
                    std::this_thread::sleep_for(step);
                }
            }
        }

        std::lock_guard<std::mutex> lk(*buf_mu);
        last_act->store(InteractiveSession::now_ms(), std::memory_order_relaxed);
        std::uint64_t dropped = 0;
        std::string raw = buf->read_unread(&dropped);
        std::string text = sanitize_terminal_output(raw);
        if (dropped > 0) {
            text = truncation_notice(dropped) + text;
        }
        return std::make_pair(std::move(text), alive->load(std::memory_order_relaxed));
    }

    bool close(std::string_view id) {
        std::string key(text_util::trim(id));
        std::unique_ptr<InteractiveSession> removed;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = sessions_.find(key);
            if (it == sessions_.end()) {
                return false;
            }
            removed = std::move(it->second);
            sessions_.erase(it);
        }
        if (removed) {
            removed->is_alive->store(false, std::memory_order_relaxed);
            removed->shutdown_and_reap();
        }
        return true;
    }

    Json list() {
        reap_idle_and_deferred();
        std::lock_guard<std::mutex> lk(mu_);
        const auto now = InteractiveSession::now_ms();
        Json arr = Json::array();
        for (auto& [key, sess] : sessions_) {
            (void)sess->reaper.reap_if_exited();
            std::lock_guard<std::mutex> blk(*sess->buf_mu);
            auto idle_ms = std::max<std::int64_t>(
                0, now - sess->last_activity_ms->load(std::memory_order_relaxed));
            Json item = Json::object();
            item["session_id"] = Json(sess->id);
            item["pid"] = Json(static_cast<std::int64_t>(sess->pid));
            item["is_alive"] = Json(sess->is_alive->load(std::memory_order_relaxed));
            item["idle_seconds"] = Json(idle_ms / 1000);
            item["retained_bytes"] = Json(static_cast<std::int64_t>(sess->buffer->retained_bytes()));
            item["total_bytes_read"] = Json(static_cast<std::int64_t>(sess->buffer->retained_bytes()));
            item["dropped_bytes"] = Json(static_cast<std::int64_t>(sess->buffer->dropped_bytes));
            item["truncated"] = Json(sess->buffer->truncated());
            item["child_reaped"] = Json(sess->reaper.is_reaped());
            if (auto st = sess->reaper.exit_status(); st.has_value()) {
                item["child_exit_status"] = Json(static_cast<std::int64_t>(*st));
            } else {
                item["child_exit_status"] = Json(nullptr);
            }
            arr.push_back(std::move(item));
        }
        return arr;
    }

    void kill_all() {
        std::map<std::string, std::unique_ptr<InteractiveSession>> drained;
        {
            std::lock_guard<std::mutex> lk(mu_);
            drained.swap(sessions_);
        }
        for (auto& [_, sess] : drained) {
            if (sess) {
                sess->is_alive->store(false, std::memory_order_relaxed);
                sess->shutdown_and_reap();
            }
        }
        drained.clear();
        {
            std::lock_guard<std::mutex> lk(*deferred_mu_);
            (void)deferred_->drain();
        }
    }

private:
    std::mutex mu_;
    std::map<std::string, std::unique_ptr<InteractiveSession>> sessions_;
    std::shared_ptr<std::mutex> deferred_mu_;
    std::shared_ptr<DeferredReapQueue> deferred_;
    std::atomic<std::uint64_t> next_id_{1};
};

PtyManager& global_pty_manager() {
    static PtyManager* mgr = new PtyManager();
    return *mgr;
}

#endif // !_WIN32

std::optional<std::string> extract_session_id_arg(const Json& args,
                                                  std::string_view tool_name,
                                                  bool allow_missing,
                                                  ToolError* err_out) {
    const Json* val = args.get("id");
    if (!val || val->is_null()) {
        val = args.get("session_id");
    }
    if (!val || val->is_null()) {
        if (allow_missing) {
            return std::nullopt;
        }
        if (err_out) {
            *err_out = ToolError::bad_arguments(
                std::string(tool_name), "missing string field `id` or `session_id`");
        }
        return std::nullopt;
    }
    if (auto s = val->as_str_opt(); s.has_value()) {
        if (!text_util::trim(*s).empty()) {
            return std::string(*s);
        }
    }
    if (auto n = val->as_i64_opt(); n.has_value()) {
        return std::to_string(*n);
    }
    if (auto u = val->as_u64_opt(); u.has_value()) {
        return std::to_string(*u);
    }
    if (err_out) {
        *err_out = ToolError::bad_arguments(
            std::string(tool_name), "missing string field `id` or `session_id`");
    }
    return std::nullopt;
}

} // namespace

void set_sandbox_reentry_supported(bool supported) noexcept {
    g_sandbox_reentry_supported.store(supported, std::memory_order_release);
}

bool is_sandbox_reentry_supported() noexcept {
    return g_sandbox_reentry_supported.load(std::memory_order_acquire);
}

std::string sanitize_terminal_output(std::string_view text) {
    // Pass 1: strip OSC sequences: ESC ] <digits> ; ... (BEL | ESC \)
    std::string without_osc;
    without_osc.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == ']') {
            std::size_t j = i + 2;
            std::size_t digit_start = j;
            while (j < text.size() && text[j] >= '0' && text[j] <= '9') {
                ++j;
            }
            if (j > digit_start && j < text.size() && text[j] == ';') {
                ++j;
                bool terminated = false;
                while (j < text.size()) {
                    if (text[j] == '\x07') {
                        ++j;
                        terminated = true;
                        break;
                    }
                    if (text[j] == '\x1b' && j + 1 < text.size() && text[j + 1] == '\\') {
                        j += 2;
                        terminated = true;
                        break;
                    }
                    ++j;
                }
                if (terminated) {
                    i = j;
                    continue;
                }
            }
        }
        without_osc.push_back(text[i]);
        ++i;
    }

    // Pass 2: strip BEL, BS, and control chars < 0x20 except \n, \r, \t, ESC (0x1b).
    // Preserve all high bytes (>= 0x80) so valid UTF-8 sequences stay intact.
    std::string out;
    out.reserve(without_osc.size());
    for (char c : without_osc) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc == 0x07U || uc == 0x08U) {
            continue;
        }
        if (uc >= 0x20U || uc == '\n' || uc == '\r' || uc == '\t' || uc == 0x1bU) {
            out.push_back(c);
        }
    }
    return out;
}

bool is_optout_value(std::string_view raw) noexcept {
    std::string_view trimmed = text_util::trim(raw);
    return text_util::eq_ignore_ascii_case(trimmed, "1") ||
           text_util::eq_ignore_ascii_case(trimmed, "true") ||
           text_util::eq_ignore_ascii_case(trimmed, "yes") ||
           text_util::eq_ignore_ascii_case(trimmed, "on");
}

std::string SandboxSkip::label() const {
    switch (kind) {
        case SandboxSkipKind::OptOut:
            return "explicit opt-out (" + setting + ")";
        case SandboxSkipKind::UnsupportedPlatform:
            return "platform has no sandbox backend";
        case SandboxSkipKind::TestHarnessExe:
            return "test-harness binary does not implement " + std::string(SANDBOX_EXEC_ARG);
    }
    return "unknown";
}

std::string_view SandboxDecision::mode() const noexcept {
    switch (kind) {
        case SandboxDecisionKind::Apply:         return "sandbox-re-entry";
        case SandboxDecisionKind::Skip:          return "unsandboxed";
        case SandboxDecisionKind::UnresolvedExe: return "hard-fail";
    }
    return "hard-fail";
}

SandboxDecision should_apply_sandbox(const SandboxInputs& inputs) {
    // 1. Explicit user opt-out first.
    if (inputs.opt_out.is_explicit) {
        SandboxDecision d;
        d.kind = SandboxDecisionKind::Skip;
        d.resolved_exe = inputs.resolved_exe;
        d.skip = SandboxSkip{SandboxSkipKind::OptOut, inputs.opt_out.setting};
        return d;
    }

    // 2. No sandbox backend on this platform.
    if (!inputs.backend_supported) {
        SandboxDecision d;
        d.kind = SandboxDecisionKind::Skip;
        d.resolved_exe = inputs.resolved_exe;
        d.skip = SandboxSkip{SandboxSkipKind::UnsupportedPlatform, {}};
        return d;
    }

    // 3. Test-harness binary cannot speak the re-entry protocol.
    if (inputs.test_harness_exe) {
        SandboxDecision d;
        d.kind = SandboxDecisionKind::Skip;
        d.resolved_exe = inputs.resolved_exe;
        d.skip = SandboxSkip{SandboxSkipKind::TestHarnessExe, {}};
        return d;
    }

    // 4. Fail-closed default.
    if (inputs.resolved_exe.has_value()) {
        SandboxDecision d;
        d.kind = SandboxDecisionKind::Apply;
        d.resolved_exe = inputs.resolved_exe;
        return d;
    }
    SandboxDecision d;
    d.kind = SandboxDecisionKind::UnresolvedExe;
    return d;
}

void log_sandbox_decision(const SandboxDecision& decision) {
    const std::string resolved_str =
        decision.resolved_exe.has_value() ? decision.resolved_exe->string() : "<unresolved>";
    async::log_debug("pty",
                     "pty sandbox decision: resolved_exe=" + resolved_str +
                         " mode=" + std::string(decision.mode()));
    if (decision.kind == SandboxDecisionKind::Apply) {
        async::log_info("pty",
                        "terminal commands are sandboxed via the re-entry child "
                        "(Landlock on Linux, Seatbelt on macOS) [exe=" +
                            resolved_str + "]");
    } else if (decision.kind == SandboxDecisionKind::Skip) {
        std::string reason = decision.skip.has_value() ? decision.skip->label() : "unknown";
        async::log_warn("pty",
                        "pty sandbox SKIPPED: this command runs WITHOUT the sandbox (" + reason +
                            ") [exe=" + resolved_str + "]");
    } else {
        async::log_error("pty",
                         "pty sandbox REQUIRED but the executable path could not be resolved; "
                         "refusing to run unsandboxed");
    }
}

void SharedBuffer::push(std::string_view chunk) {
    output.append(chunk.data(), chunk.size());

    // Reclaim already-read prefix first.
    if (read_offset > 0) {
        if (read_offset >= output.size()) {
            output.clear();
        } else {
            output.erase(0, read_offset);
        }
        read_offset = 0;
    }

    if (output.size() <= PTY_OUTPUT_BUFFER_CAP) {
        return;
    }

    std::size_t cut = output.size() - PTY_OUTPUT_BUFFER_CAP;
    while (cut < output.size() && !is_utf8_lead_byte(static_cast<unsigned char>(output[cut]))) {
        ++cut;
    }
    if (cut == 0) {
        return;
    }

    output.erase(0, cut);
    read_offset = 0;
    dropped_bytes += static_cast<std::uint64_t>(cut);
    pending_dropped_bytes += static_cast<std::uint64_t>(cut);
}

std::string SharedBuffer::read_unread(std::uint64_t* dropped_since_last) {
    std::string unread;
    if (read_offset < output.size()) {
        unread.assign(output.data() + read_offset, output.size() - read_offset);
        read_offset = output.size();
    }
    const std::uint64_t dropped = std::exchange(pending_dropped_bytes, 0);
    if (dropped_since_last) {
        *dropped_since_last = dropped;
    }
    return unread;
}

std::string truncation_notice(std::uint64_t dropped_bytes) {
    return "[" + std::to_string(dropped_bytes) +
           " bytes of earlier output discarded: interactive PTY buffer capped at " +
           std::to_string(PTY_OUTPUT_BUFFER_CAP) + " bytes]\n";
}

bool kill_process_group(int pid, int* err_no) {
#ifndef _WIN32
    if (pid <= 0) {
        return true;
    }
    if (::kill(-pid, SIGKILL) == 0) {
        return true;
    }
    int err = errno;
    if (err == ESRCH || err == EPERM) {
        return true;
    }
    if (err_no) {
        *err_no = err;
    }
    return false;
#else
    (void)pid;
    (void)err_no;
    return true;
#endif
}

DispatchOutcome run_command(const Json& args, const async::CancelToken* cancel) {
    ToolError arg_err;
    auto cmd_opt = fs::str_arg(args, "command", tool_names::TOOL_RUN_COMMAND, &arg_err);
    if (!cmd_opt.has_value()) {
        return DispatchOutcome{std::nullopt, std::move(arg_err)};
    }

    std::optional<std::uint64_t> requested_timeout;
    if (const Json* t = args.get("timeout_seconds"); t && !t->is_null()) {
        requested_timeout = t->as_u64_opt();
    } else if (const Json* t2 = args.get("timeout"); t2 && !t2->is_null()) {
        requested_timeout = t2->as_u64_opt();
    }
    const std::uint64_t timeout_secs = config::effective_command_timeout_secs(requested_timeout);
    const auto timeout = std::chrono::seconds(timeout_secs);

#ifdef _WIN32
    (void)cancel;
    return DispatchOutcome{std::nullopt, ToolError::execution("run_command requires POSIX PTY")};
#else
    const auto cwd = get_workspace_root();
    ToolError spec_err;
    auto spec = build_spawn_spec(*cmd_opt, cwd, &spec_err);
    if (!spec.has_value()) {
        return DispatchOutcome{std::nullopt, std::move(spec_err)};
    }

    ToolError spawn_err;
    auto spawned = spawn_pty_child(*spec, cwd, 24, 80, &spawn_err);
    if (!spawned.has_value()) {
        return DispatchOutcome{std::nullopt, std::move(spawn_err)};
    }

    ChildReaper reaper(spawned->pid);
    int master_fd = spawned->master_fd;

    const auto start = std::chrono::steady_clock::now();
    std::string captured;
    std::array<char, 4096> tmp{};
    bool timed_out = false;
    bool cancelled = false;

    for (;;) {
        if ((cancel && cancel->is_cancelled()) || orchestrator::is_current_or_global_cancelled()) {
            cancelled = true;
            break;
        }
        if (std::chrono::steady_clock::now() - start >= timeout) {
            timed_out = true;
            break;
        }

        struct pollfd pfd{};
        pfd.fd = master_fd;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, 50);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            // Check if child already exited without closing slave (e.g. orphan or quiet exit).
            if (reaper.reap_if_exited().has_value()) {
                // Drain any remaining buffered bytes with a quick non-blocking poll.
                struct pollfd drain_pfd{master_fd, POLLIN, 0};
                while (::poll(&drain_pfd, 1, 10) > 0 && (drain_pfd.revents & POLLIN)) {
                    ssize_t n = ::read(master_fd, tmp.data(), tmp.size());
                    if (n > 0) {
                        captured.append(tmp.data(), static_cast<std::size_t>(n));
                    } else {
                        break;
                    }
                }
                break;
            }
            continue;
        }
        if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = ::read(master_fd, tmp.data(), tmp.size());
            if (n > 0) {
                captured.append(tmp.data(), static_cast<std::size_t>(n));
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
    }

    // Always tear down process group & reap child exactly once, then close master fd.
    (void)reaper.kill_and_reap(PTY_REAP_GRACE, true);
    ::close(master_fd);

    if (cancelled) {
        return DispatchOutcome{ToolResult::ok("[command aborted by cancellation signal]"), std::nullopt};
    }
    if (timed_out) {
        return DispatchOutcome{
            ToolResult::ok("[command timed out after " + std::to_string(timeout_secs) +
                           "s and was killed]"),
            std::nullopt,
        };
    }

    std::string cleaned = sanitize_terminal_output(captured);
    while (!cleaned.empty() && (cleaned.back() == '\n' || cleaned.back() == '\r')) {
        cleaned.pop_back();
    }
    return DispatchOutcome{ToolResult::ok(std::move(cleaned)), std::nullopt};
#endif
}

DispatchOutcome pty_spawn(const Json& args) {
#ifdef _WIN32
    (void)args;
    return DispatchOutcome{std::nullopt, ToolError::execution("pty_spawn requires POSIX PTY")};
#else
    ToolError err;
    auto id_opt = extract_session_id_arg(args, tool_names::TOOL_PTY_SPAWN, true, &err);
    std::string id = id_opt.has_value() ? *id_opt : global_pty_manager().allocate_next_id();

    auto cmd_opt = fs::str_arg(args, "command", tool_names::TOOL_PTY_SPAWN, &err);
    if (!cmd_opt.has_value()) {
        return DispatchOutcome{std::nullopt, std::move(err)};
    }

    std::uint16_t rows = 24;
    if (const Json* r = args.get("rows"); r && r->as_u64_opt().has_value()) {
        rows = static_cast<std::uint16_t>(*r->as_u64_opt());
    }
    std::uint16_t cols = 80;
    if (const Json* c = args.get("cols"); c && c->as_u64_opt().has_value()) {
        cols = static_cast<std::uint16_t>(*c->as_u64_opt());
    }

    auto cwd = get_workspace_root();
    auto output = global_pty_manager().spawn(id, *cmd_opt, cwd, rows, cols, &err);
    if (!output.has_value()) {
        return DispatchOutcome{std::nullopt, std::move(err)};
    }
    return DispatchOutcome{
        ToolResult::ok("PTY session '" + id + "' started.\nOutput:\n" + *output),
        std::nullopt,
    };
#endif
}

DispatchOutcome pty_write(const Json& args) {
#ifdef _WIN32
    (void)args;
    return DispatchOutcome{std::nullopt, ToolError::execution("pty_write requires POSIX PTY")};
#else
    ToolError err;
    auto id_opt = extract_session_id_arg(args, tool_names::TOOL_PTY_WRITE, false, &err);
    if (!id_opt.has_value()) {
        return DispatchOutcome{std::nullopt, std::move(err)};
    }
    auto input_opt = fs::str_arg(args, "input", tool_names::TOOL_PTY_WRITE, &err);
    if (!input_opt.has_value()) {
        return DispatchOutcome{std::nullopt, std::move(err)};
    }
    std::uint64_t wait_ms = 300;
    if (const Json* w = args.get("wait_ms"); w && w->as_u64_opt().has_value()) {
        wait_ms = *w->as_u64_opt();
    }

    auto res = global_pty_manager().write(*id_opt, *input_opt, wait_ms, &err);
    if (!res.has_value()) {
        return DispatchOutcome{std::nullopt, std::move(err)};
    }
    return DispatchOutcome{
        ToolResult::ok(std::string("Status: alive=") + (res->second ? "true" : "false") +
                       "\nOutput:\n" + res->first),
        std::nullopt,
    };
#endif
}

DispatchOutcome pty_read(const Json& args) {
#ifdef _WIN32
    (void)args;
    return DispatchOutcome{std::nullopt, ToolError::execution("pty_read requires POSIX PTY")};
#else
    ToolError err;
    auto id_opt = extract_session_id_arg(args, tool_names::TOOL_PTY_READ, false, &err);
    if (!id_opt.has_value()) {
        return DispatchOutcome{std::nullopt, std::move(err)};
    }
    std::uint64_t wait_ms = 0;
    if (const Json* w = args.get("wait_ms"); w && w->as_u64_opt().has_value()) {
        wait_ms = *w->as_u64_opt();
    }

    auto res = global_pty_manager().read(*id_opt, wait_ms, &err);
    if (!res.has_value()) {
        return DispatchOutcome{std::nullopt, std::move(err)};
    }
    return DispatchOutcome{
        ToolResult::ok(std::string("Status: alive=") + (res->second ? "true" : "false") +
                       "\nOutput:\n" + res->first),
        std::nullopt,
    };
#endif
}

DispatchOutcome pty_close(const Json& args) {
#ifdef _WIN32
    (void)args;
    return DispatchOutcome{std::nullopt, ToolError::execution("pty_close requires POSIX PTY")};
#else
    ToolError err;
    auto id_opt = extract_session_id_arg(args, tool_names::TOOL_PTY_CLOSE, false, &err);
    if (!id_opt.has_value()) {
        return DispatchOutcome{std::nullopt, std::move(err)};
    }
    bool closed = global_pty_manager().close(*id_opt);
    if (closed) {
        return DispatchOutcome{ToolResult::ok("PTY session '" + *id_opt + "' closed."), std::nullopt};
    }
    return DispatchOutcome{ToolResult::ok("PTY session '" + *id_opt + "' was not running."), std::nullopt};
#endif
}

DispatchOutcome pty_list(const Json& /*args*/) {
#ifdef _WIN32
    return DispatchOutcome{ToolResult::ok("[]"), std::nullopt};
#else
    Json list = global_pty_manager().list();
    return DispatchOutcome{ToolResult::ok(list.dump_pretty()), std::nullopt};
#endif
}

void kill_all_pty_sessions() {
#ifndef _WIN32
    global_pty_manager().kill_all();
#endif
}

} // namespace marmel::harness::pty

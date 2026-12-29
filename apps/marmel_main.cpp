// SPDX-License-Identifier: AGPL-3.0-only
// Marmennill (marmel) — agentic coding assistant CLI entry point.
// Rust origin: src/main.rs.

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include "marmel/config.hpp"
#include "marmel/debug_log.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/harness/pty.hpp"
#include "marmel/harness/sandbox.hpp"
#include "marmel/harness/workspace.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/mcp/client.hpp"
#include "marmel/net/http.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/delegate.hpp"
#include "marmel/session/session.hpp"
#include "marmel/ui/raw.hpp"
#include "marmel/ui/renderer.hpp"
#include "marmel/ui/session.hpp"
#include "marmel/ui/tui/backend.hpp"
#include "marmel/ui/tui/tui.hpp"

namespace {

constexpr std::string_view MARMEL_VERSION = "0.1.0";
constexpr auto SIGNAL_RUN_GRACE = std::chrono::milliseconds(250);

struct CliArgs {
    std::optional<std::string> config;
    std::optional<std::string> model;
    std::optional<std::string> url;
    bool raw = false;
    bool debug = false;
    bool resume = false;
    bool fresh = false;
    bool keep_session = false;
    bool force_sandbox = false;
    bool disable_sandbox = false;
    std::optional<std::string> prompt;
};

void print_help() {
    std::cout
        << "marmel — autonomous agentic coding assistant\n\n"
        << "USAGE:\n"
        << "    marmel [--config <path>] [--model <model>] [--url <url>] [--raw] [--debug]\n"
        << "           [--sandbox|--no-sandbox] [--keep-session] [--resume | --fresh] [PROMPT]\n\n"
        << "FLAGS:\n"
        << "    --raw            force headless stdout (pipe-friendly) mode\n"
        << "    --debug          log all incoming and outgoing LLM and tool traffic to debug.log\n"
        << "    --config <path>  override the config file path\n"
        << "    --model <model>  override the configured model name\n"
        << "    --url <url>      override the configured backend URL\n"
        << "    --sandbox        force sandbox enforcement (overrides sandbox.disabled)\n"
        << "    --no-sandbox     disable sandbox enforcement for this run\n"
        << "    --keep-session   preserve session and runtime files in .marmel/ after completion\n"
        << "    --resume         rehydrate the previous run from .marmel/session/\n"
        << "    --fresh          start fresh even if session_resume / MARMEL_RESUME is set or the plan is unfinished\n"
        << "    --version        print version information\n"
        << "    -h, --help       print this help\n\n"
        << "ARGS:\n"
        << "    PROMPT           optional initial prompt to start the session\n";
}

CliArgs parse_args(int argc, char** argv) {
    CliArgs args;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--config") {
            if (i + 1 < argc) {
                args.config = std::string(argv[++i]);
            } else {
                std::cerr << "error: --config requires a path\n";
                std::exit(2);
            }
        } else if (arg == "--model") {
            if (i + 1 < argc) {
                args.model = std::string(argv[++i]);
            } else {
                std::cerr << "error: --model requires a model name\n";
                std::exit(2);
            }
        } else if (arg == "--url") {
            if (i + 1 < argc) {
                args.url = std::string(argv[++i]);
            } else {
                std::cerr << "error: --url requires a URL\n";
                std::exit(2);
            }
        } else if (arg == "--raw") {
            args.raw = true;
        } else if (arg == "--debug") {
            args.debug = true;
        } else if (arg == "--resume") {
            args.resume = true;
        } else if (arg == "--fresh") {
            args.fresh = true;
        } else if (arg == "--keep-session") {
            args.keep_session = true;
        } else if (arg == "--sandbox") {
            args.force_sandbox = true;
            args.disable_sandbox = false;
        } else if (arg == "--no-sandbox" || arg == "--disable-sandbox") {
            args.disable_sandbox = true;
            args.force_sandbox = false;
        } else if (arg == "--version" || arg == "-V") {
            std::cout << "marmel " << MARMEL_VERSION << "\n";
            std::exit(0);
        } else if (arg == "-h" || arg == "--help") {
            print_help();
            std::exit(0);
        } else {
            if (!args.prompt.has_value()) {
                args.prompt = std::string(arg);
            } else {
                std::cerr << "ignoring extra argument: " << arg << "\n";
            }
        }
    }
    return args;
}

std::optional<std::string_view> session_flag_error(const CliArgs& args,
                                                   const marmel::config::Config& cfg) {
    if (args.resume && args.fresh) {
        return "--resume and --fresh are mutually exclusive";
    }
    if (args.resume && !cfg.session_enabled) {
        return "--resume was requested but session capture is disabled (session_enabled = false or "
               "MARMEL_SESSION_DISABLE=1): this run would never have written the bundle it is being asked to read";
    }
    return std::nullopt;
}

bool stdout_is_terminal() noexcept {
    return ::isatty(STDOUT_FILENO) == 1;
}

// ── Signal handling (SIGINT / SIGTERM / SIGHUP) ──────────────────────────────

volatile std::sig_atomic_t g_signal_writer_fd = -1;

void posix_signal_handler(int sig) {
    // Async-signal-safe: wake watcher via self-pipe.
    const int fd = g_signal_writer_fd;
    if (fd >= 0) {
        const unsigned char b = static_cast<unsigned char>(sig);
        const ssize_t ignored = ::write(fd, &b, 1);
        (void)ignored;
    }
}

std::string_view signal_name_for(int sig) noexcept {
    switch (sig) {
        case SIGINT: return "SIGINT";
        case SIGTERM: return "SIGTERM";
#ifdef SIGHUP
        case SIGHUP: return "SIGHUP";
#endif
        default: return "SIG";
    }
}

class SignalWatcher {
public:
    SignalWatcher() = default;
    ~SignalWatcher() { stop(); }

    void install() {
        if (::pipe(pipe_fds_) != 0) {
            pipe_fds_[0] = -1;
            pipe_fds_[1] = -1;
            return;
        }
        ::fcntl(pipe_fds_[0], F_SETFL, O_NONBLOCK);
        ::fcntl(pipe_fds_[1], F_SETFL, O_NONBLOCK);
        g_signal_writer_fd = pipe_fds_[1];

        struct sigaction sa{};
        sa.sa_handler = posix_signal_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        ::sigaction(SIGINT, &sa, nullptr);
        ::sigaction(SIGTERM, &sa, nullptr);
#ifdef SIGHUP
        ::sigaction(SIGHUP, &sa, nullptr);
#endif

        watcher_ = std::thread([this]() { watch_loop(); });
    }

    void stop() {
        if (stopped_.exchange(true)) return;
        if (pipe_fds_[1] >= 0) {
            g_signal_writer_fd = -1;
            const char c = 0;
            const ssize_t ignored = ::write(pipe_fds_[1], &c, 1);
            (void)ignored;
        }
        if (watcher_.joinable()) {
            watcher_.join();
        }
        if (pipe_fds_[0] >= 0) {
            ::close(pipe_fds_[0]);
            pipe_fds_[0] = -1;
        }
        if (pipe_fds_[1] >= 0) {
            ::close(pipe_fds_[1]);
            pipe_fds_[1] = -1;
        }
        std::signal(SIGINT, SIG_DFL);
        std::signal(SIGTERM, SIG_DFL);
#ifdef SIGHUP
        std::signal(SIGHUP, SIG_DFL);
#endif
    }

    bool signalled() const noexcept { return arrived_.load(std::memory_order_acquire); }
    int signal_number() const noexcept { return exit_signal_.load(std::memory_order_acquire); }

private:
    void watch_loop() {
        std::uint32_t arrivals = 0;
        while (!stopped_.load(std::memory_order_acquire)) {
            struct pollfd pfd{pipe_fds_[0], POLLIN, 0};
            const int pr = ::poll(&pfd, 1, 100);
            if (pr > 0 && (pfd.revents & POLLIN) != 0) {
                char buf[32];
                const ssize_t n = ::read(pipe_fds_[0], buf, sizeof(buf));
                if (n > 0) {
                    for (ssize_t i = 0; i < n; ++i) {
                        if (buf[i] == 0) continue;
                        ++arrivals;
                        const int sig = static_cast<unsigned char>(buf[i]);
                        if (arrivals == 1) {
                            exit_signal_.store(sig, std::memory_order_release);
                            arrived_.store(true, std::memory_order_release);
                            marmel::orchestrator::cancel_all();
                            marmel::ui::tui::AnsiTerminal::emergency_leave_alt_screen();
                            marmel::ui::restore_terminal_state();
                            // Let the main thread perform its normal shutdown and session
                            // commit without racing commit_from_panic() concurrently; if
                            // main fails to unwind within SIGNAL_RUN_GRACE (or a second
                            // signal arrives), the emergency paths below flush before _Exit.
                        } else {
                            marmel::ui::tui::AnsiTerminal::emergency_leave_alt_screen();
                            marmel::ui::restore_terminal_state();
                            if (auto outcome = marmel::ui::session_runner::commit_from_panic();
                                outcome.attempted) {
                                std::cerr << "signal " << signal_name_for(sig)
                                          << ": session flush: " << outcome.detail << "\n";
                            }
                            std::cerr << "run stopped by " << signal_name_for(sig)
                                      << ": exiting " << (128 + sig) << "\n";
                            std::_Exit(128 + sig);
                        }
                    }
                }
            }
            if (arrivals > 0) {
                if (first_at_ticks_ == 0) {
                    first_at_ticks_ = 1;
                    first_at_ = std::chrono::steady_clock::now();
                } else if (std::chrono::steady_clock::now() - first_at_ >= SIGNAL_RUN_GRACE) {
                    marmel::ui::tui::AnsiTerminal::emergency_leave_alt_screen();
                    marmel::ui::restore_terminal_state();
                    const int sig = exit_signal_.load(std::memory_order_acquire);
                    if (auto outcome = marmel::ui::session_runner::commit_from_panic();
                        outcome.attempted) {
                        std::cerr << "signal " << signal_name_for(sig)
                                  << ": session flush: " << outcome.detail << "\n";
                    }
                    std::cerr << "run stopped by " << signal_name_for(sig)
                              << ": exiting " << (128 + sig) << "\n";
                    std::_Exit(128 + sig);
                }
            }
        }
    }

    int pipe_fds_[2] = {-1, -1};
    std::thread watcher_;
    std::atomic<bool> stopped_{false};
    std::atomic<bool> arrived_{false};
    std::atomic<int> exit_signal_{0};
    int first_at_ticks_ = 0;
    std::chrono::steady_clock::time_point first_at_{};
};

// ── Startup hooks ────────────────────────────────────────────────────────────

void report_tls_trust_store_verdict() {
    marmel::net::init_curl_global();
    const auto probe = marmel::net::probe_tls_trust_store();
    if (!probe.available) {
        const std::string detail = probe.diagnostic.empty()
            ? "no usable TLS CA trust store found on this host"
            : probe.diagnostic;
        std::cerr << "warning: " << detail << "\n"
                  << "hint: install your OS CA bundle (e.g. the 'ca-certificates' package) or point "
                     "marmel at a CA bundle via SSL_CERT_FILE or SSL_CERT_DIR.\n";
        marmel::debug_log::log_custom("startup", "TLS trust store unavailable: " + detail);
    }
}

void setup_terminate_and_crash_hooks() {
    std::set_terminate([]() {
        marmel::ui::tui::AnsiTerminal::emergency_leave_alt_screen();
        marmel::ui::restore_terminal_state();
        const auto outcome = marmel::ui::session_runner::commit_from_panic();
        std::cerr << "session flush: " << outcome.detail << "\n";
        std::abort();
    });
}

} // namespace

int main(int argc, char** argv) {
    // Register that this production executable implements `--internal-sandbox-exec` re-entry
    // (name-blind; test binaries leave this false just like Rust's cfg!(test)).
    marmel::harness::pty::set_sandbox_reentry_supported(true);

    // 1. Sandbox re-entry fast path (--internal-sandbox-exec <cwd> <command>).
    if (argc >= 2 && std::string_view(argv[1]) == marmel::harness::pty::SANDBOX_EXEC_ARG) {
        const std::string cwd_raw = (argc >= 3) ? std::string(argv[2]) : std::string(".");
        const std::string command = (argc >= 4) ? std::string(argv[3]) : std::string{};
        return marmel::harness::sandbox::run_sandbox_reentry(std::filesystem::path(cwd_raw), command);
    }

    const CliArgs args = parse_args(argc, argv);

    std::error_code cwd_ec;
    const std::filesystem::path cwd = std::filesystem::current_path(cwd_ec);
    const std::filesystem::path workspace_root = cwd_ec ? std::filesystem::path(".") : cwd;
    marmel::harness::set_workspace_root(workspace_root);

    // 2. Load configuration and apply CLI overrides.
    marmel::config::Config cfg;
    try {
        cfg = marmel::config::load(args.config.has_value()
                                       ? std::optional<std::string_view>(*args.config)
                                       : std::nullopt);
    } catch (const std::exception& ex) {
        std::cerr << "error: failed to load configuration: " << ex.what() << "\n";
        return 1;
    }

    if (args.debug) cfg.debug = true;
    if (args.model.has_value()) cfg.model = *args.model;
    if (args.url.has_value()) cfg.backend_url = *args.url;
    if (args.force_sandbox) cfg.sandbox_disabled = false;
    if (args.disable_sandbox) cfg.sandbox_disabled = true;

    if (const auto message = session_flag_error(args, cfg); message.has_value()) {
        std::cerr << "error: " << *message << "\n";
        return 2;
    }

    marmel::config::set_active(cfg);
    marmel::ui::session_runner::set_resume_request(args.resume, args.fresh);
    marmel::manager::set_keep_session(args.keep_session);

    auto workspace = marmel::harness::workspace::Workspace::create_default();
    if (workspace.has_value()) {
        // Rotate .marmel/marmel.log on startup (5 MiB max size, 3 backup generations).
        marmel::harness::workspace::rotate_log_file(
            workspace->log_path(), 5ULL * 1024ULL * 1024ULL, 3);
    }

    if (cfg.debug) {
        std::filesystem::path debug_path =
            workspace.has_value() ? (workspace->root() / "debug.log")
                                  : std::filesystem::path("debug.log");
        marmel::debug_log::init(debug_path);
    }

    const bool use_raw = args.raw || cfg.ui_mode == "raw" || !stdout_is_terminal();

    // 3. Install crash/terminate hook and POSIX signal watcher before MCP boot.
    setup_terminate_and_crash_hooks();
    SignalWatcher signal_watcher;
    signal_watcher.install();

    // 4. Non-fatal TLS trust store probe: prints actionable stderr warning without crashing.
    report_tls_trust_store_verdict();

    // 5. Async MCP boot startup (never blocks UI startup).
    std::shared_ptr<marmel::mcp::McpManager> mcp_manager;
    std::atomic<bool> mcp_stop{false};
    std::thread mcp_watcher;
    if (!cfg.mcp_servers.empty()) {
        mcp_manager = marmel::mcp::McpManager::boot_async(cfg.mcp_servers);
        marmel::harness::set_mcp_manager(mcp_manager);
        mcp_watcher = std::thread([mgr = mcp_manager, &mcp_stop]() {
            mgr->wait_until_boot_complete();
            if (mcp_stop.load(std::memory_order_acquire)) return;
            const auto st = mgr->boot_status();
            if (st.complete && st.servers_failed < st.servers_total && st.servers_ready > 0) {
                marmel::harness::set_mcp_manager(mgr);
            }
        });
    }

    // 6. Boot OrchestratorManager.
    auto manager = std::make_shared<marmel::orchestrator::OrchestratorManager>(cfg);
    marmel::orchestrator::set_global_orchestrator(manager);

    // 7. Dispatch to raw or TUI UI loop.
    std::string err_msg;
    bool restore_refused = false;
    bool ok = false;
    if (use_raw) {
        ok = marmel::ui::raw::run(cfg, args.prompt, manager, &err_msg, &restore_refused);
    } else {
        ok = marmel::ui::tui::run(cfg, args.prompt, manager, &err_msg, &restore_refused);
    }

    // 8. Bounded teardown: stop watcher, cancel workers, reap MCP children.
    signal_watcher.stop();
    marmel::orchestrator::cancel_all();
    mcp_stop.store(true, std::memory_order_release);
    if (mcp_manager) {
        mcp_manager->shutdown();
    }
    if (mcp_watcher.joinable()) {
        mcp_watcher.join();
    }
    marmel::harness::clear_mcp_manager();

    if (signal_watcher.signalled()) {
        const int sig = signal_watcher.signal_number();
        const int exit_code = 128 + sig;
        std::cerr << "run stopped by " << signal_name_for(sig)
                  << ": exiting " << exit_code << "\n";
        return exit_code;
    }

    if (!ok) {
        if (!err_msg.empty()) {
            std::cerr << err_msg << "\n";
        }
        // Refused --resume maps cleanly via typed flag to named exit code 3 (EXIT_RESTORE_REFUSED).
        if (restore_refused) {
            return marmel::session::EXIT_RESTORE_REFUSED;
        }
        return 1;
    }

    // 9. Post-run cleanup of completed plan files unless --keep-session.
    if (!marmel::manager::keep_session()) {
        marmel::manager::Plan plan;
        plan.cleanup_completed();
    }
    return 0;
}

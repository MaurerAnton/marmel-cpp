// SPDX-License-Identifier: AGPL-3.0-only
// PTY shell execution with process-group isolation, bounded interactive PTY
// ring buffer, child reaping + deferred reap queue, and fail-closed sandbox
// decision contract.
// Rust origin: src/harness/pty.rs.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/harness/common.hpp"
#include "marmel/json.hpp"

namespace marmel::harness::pty {

inline constexpr std::uint64_t DEFAULT_TIMEOUT_SECS = 60;
inline constexpr std::size_t PTY_OUTPUT_BUFFER_CAP = 256 * 1024;
inline constexpr std::chrono::milliseconds PTY_REAP_GRACE{500};
inline constexpr std::chrono::milliseconds PTY_REAP_GRACE_INTERACTIVE{100};
inline constexpr std::string_view ULIMIT_FILE_BLOCKS = "4194304";
inline constexpr std::string_view ULIMIT_FILE_BLOCKS_FALLBACK = "2097152";
inline constexpr std::string_view SANDBOX_EXEC_ARG = "--internal-sandbox-exec";
inline constexpr std::string_view SANDBOX_OPTOUT_ENV = "MARMEL_DISABLE_SANDBOX";

/// Strip OSC sequences, BEL, BS, and non-printable control chars (preserving CSI ESC).
std::string sanitize_terminal_output(std::string_view text);

/// True only for unambiguous truthy opt-out values ("1", "true", "yes", "on").
bool is_optout_value(std::string_view raw) noexcept;

struct OptOut {
    bool is_explicit = false;
    std::string setting;

    static OptOut none() { return OptOut{false, {}}; }
    static OptOut make_explicit(std::string s) { return OptOut{true, std::move(s)}; }
    bool operator==(const OptOut& o) const = default;
};

struct SandboxInputs {
    bool backend_supported = false;
    bool test_harness_exe = false;
    std::optional<std::filesystem::path> resolved_exe;
    OptOut opt_out;
};

enum class SandboxSkipKind {
    OptOut,
    UnsupportedPlatform,
    TestHarnessExe,
};

struct SandboxSkip {
    SandboxSkipKind kind = SandboxSkipKind::UnsupportedPlatform;
    std::string setting;

    std::string label() const;
    bool operator==(const SandboxSkip& o) const = default;
};

enum class SandboxDecisionKind {
    Apply,
    Skip,
    UnresolvedExe,
};

struct SandboxDecision {
    SandboxDecisionKind kind = SandboxDecisionKind::UnresolvedExe;
    std::optional<std::filesystem::path> resolved_exe;
    std::optional<SandboxSkip> skip;

    std::string_view mode() const noexcept;
    bool operator==(const SandboxDecision& o) const = default;
};

SandboxDecision should_apply_sandbox(const SandboxInputs& inputs);
void log_sandbox_decision(const SandboxDecision& decision);

/// Bounded ring buffer for interactive PTY output (256 KiB cap, UTF-8 boundary safe).
struct SharedBuffer {
    std::string output;
    std::size_t read_offset = 0;
    std::uint64_t dropped_bytes = 0;
    std::uint64_t pending_dropped_bytes = 0;
    bool eof = false;

    void push(std::string_view chunk);
    std::string read_unread(std::uint64_t* dropped_since_last = nullptr);
    std::size_t retained_bytes() const noexcept { return output.size(); }
    bool truncated() const noexcept { return dropped_bytes > 0; }
};

/// Mark whether the current executable implements `--internal-sandbox-exec` re-entry.
/// Production `marmel_main` registers `true` at startup (name-blind); test binaries leave it `false`.
void set_sandbox_reentry_supported(bool supported) noexcept;
bool is_sandbox_reentry_supported() noexcept;

std::string truncation_notice(std::uint64_t dropped_bytes);

/// Send SIGKILL to an entire Unix process group (-pgid). ESRCH is treated as success.
bool kill_process_group(int pid, int* err_no = nullptr);

/// Execute a one-shot command in a dedicated PTY (Unix) with process-group
/// isolation, timeout clamping, cancellation, and sandbox re-entry.
DispatchOutcome run_command(const Json& args, const async::CancelToken* cancel = nullptr);

/// Interactive persistent PTY session tools.
DispatchOutcome pty_spawn(const Json& args);
DispatchOutcome pty_write(const Json& args);
DispatchOutcome pty_read(const Json& args);
DispatchOutcome pty_close(const Json& args);
DispatchOutcome pty_list(const Json& args);

/// Terminate and reap all active interactive PTY sessions (called on shutdown/abort).
void kill_all_pty_sessions();

} // namespace marmel::harness::pty

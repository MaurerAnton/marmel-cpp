// SPDX-License-Identifier: AGPL-3.0-only
// Platform-neutral sandbox policy allow-list, fail-closed enforcement contract,
// Linux Landlock LSM syscall backend (v1-v5), and re-entry protocol.
// Rust origin: src/harness/sandbox.rs.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/harness/pty.hpp"

namespace marmel::harness::sandbox {

inline constexpr int SANDBOX_REFUSE_EXIT_CODE = 73; // EX_UNAVAILABLE
inline constexpr std::string_view SANDBOX_EXTRA_RO_PATHS_ENV = "MARMEL_SANDBOX_EXTRA_RO_PATHS";

enum class SandboxErrorKind {
    Unavailable,
    RuleSetup,
    Enforcement,
};

struct SandboxError {
    SandboxErrorKind kind = SandboxErrorKind::Unavailable;
    std::string path;
    std::string reason;

    std::string_view kind_str() const noexcept;
    std::string message() const;
    bool operator==(const SandboxError& o) const = default;
};

enum class SandboxAttemptKind {
    FullyEnforced,
    PartiallyEnforced,
    NotEnforced,
    Unavailable,
    RuleFailed,
    EnforcementFailed,
};

struct SandboxAttempt {
    SandboxAttemptKind kind = SandboxAttemptKind::Unavailable;
    std::string path;
    std::string reason;

    bool operator==(const SandboxAttempt& o) const = default;
};

enum class Grant {
    ReadWrite,
    ReadOnly,
};

struct PolicyPath {
    std::filesystem::path path;
    Grant grant = Grant::ReadOnly;
    bool required = false;

    bool operator==(const PolicyPath& o) const = default;
};

enum class ExtraPathSkip {
    NotAbsolute,
    Duplicate,
    Missing,
};

std::string_view extra_path_skip_reason(ExtraPathSkip skip) noexcept;
std::string extra_path_skip_note(std::string_view path, ExtraPathSkip skip);

bool backend_supports_current_platform() noexcept;

/// Fail-closed mapping from attempt result to optional SandboxError (nullopt = Ok).
std::optional<SandboxError> sandbox_outcome(const SandboxAttempt& attempt);

/// Read and parse operator opt-out from MARMEL_DISABLE_SANDBOX.
pty::OptOut opt_out_from_env();
pty::OptOut opt_out_from_value(std::optional<std::string_view> raw);

/// Environment transport for sandbox_extra_readonly_paths.
std::vector<std::string> extra_readonly_paths_from_env();
std::vector<std::string> extra_readonly_paths_from_value(std::optional<std::string_view> raw);
std::optional<std::string> extra_readonly_paths_to_env(const std::vector<std::string>& paths);

/// Build the shared allow-list consumed by both Landlock (Linux) and SBPL (macOS).
std::vector<PolicyPath> policy_paths(const std::filesystem::path& workspace_root,
                                     const std::vector<std::string>& extra_readonly_paths);

std::vector<PolicyPath> policy_paths_with_env(
    const std::filesystem::path& workspace_root,
    const std::vector<std::string>& extra_readonly_paths,
    const std::optional<std::filesystem::path>& home,
    const std::optional<std::filesystem::path>& cargo_home,
    const std::optional<std::filesystem::path>& rustup_home);

/// Apply the host sandbox backend (Linux Landlock / macOS Seatbelt) to the current process.
/// Returns nullopt on success, or SandboxError when fail-closed refusal is required.
std::optional<SandboxError> apply_sandbox(const std::filesystem::path& workspace_root);
std::optional<SandboxError> apply_sandbox_with_extra_readonly_paths(
    const std::filesystem::path& workspace_root,
    const std::vector<std::string>& extra_readonly_paths);

enum class EnforcementKind {
    Established,
    Skipped,
    Failed,
};

struct Enforcement {
    EnforcementKind kind = EnforcementKind::Failed;
    std::string setting;
    std::string reason;

    static Enforcement established() { return {EnforcementKind::Established, {}, {}}; }
    static Enforcement skipped(std::string s) { return {EnforcementKind::Skipped, std::move(s), {}}; }
    static Enforcement failed(std::string r) { return {EnforcementKind::Failed, {}, std::move(r)}; }
    bool operator==(const Enforcement& o) const = default;
};

enum class ReentryActionKind {
    Exec,
    Refuse,
};

struct ReentryAction {
    ReentryActionKind kind = ReentryActionKind::Refuse;
    std::string reason;
    int exit_code = SANDBOX_REFUSE_EXIT_CODE;

    bool operator==(const ReentryAction& o) const = default;
};

ReentryAction reentry_action(const pty::SandboxDecision& decision, const Enforcement& enforcement);
std::string refusal_message(std::string_view reason);
std::string optout_warning(std::string_view setting);

/// Execute the `--internal-sandbox-exec <cwd> <command>` child re-entry entrypoint.
/// Does not return on successful exec; returns exit code (SANDBOX_REFUSE_EXIT_CODE on refusal).
int run_sandbox_reentry(const std::filesystem::path& workspace_root,
                        const std::string& shell_command);

} // namespace marmel::harness::sandbox

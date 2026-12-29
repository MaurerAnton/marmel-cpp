// SPDX-License-Identifier: AGPL-3.0-only
// macOS Seatbelt SBPL profile emitter (cross-platform testable) and macOS
// Seatbelt enforcement backend (sandbox_init_with_parameters / sandbox_check).
// Rust origin: src/harness/sbpl.rs + src/harness/sandbox_seatbelt.rs.
#pragma once

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace marmel::harness::sandbox {
struct SandboxAttempt;
} // namespace marmel::harness::sandbox

namespace marmel::harness::sbpl {

inline constexpr std::string_view TMPDIR_ENV = "TMPDIR";
inline constexpr std::string_view PATH_ENV = "PATH";
inline constexpr std::array<std::string_view, 2> SENSITIVE_DENIED_BASENAMES = {".ssh", ".gnupg"};

struct SbplEnv {
    std::optional<std::filesystem::path> home;
    std::optional<std::filesystem::path> cargo_home;
    std::optional<std::filesystem::path> rustup_home;
    std::optional<std::filesystem::path> tmpdir;
    std::optional<std::string> path_env;
};

/// Escape a path string for SBPL double-quoted string literal.
std::string escape_sbpl_string(std::string_view raw);

/// Render a complete Seatbelt SBPL s-expression profile for `workspace_root`
/// and optional `extra_readonly_paths`, using current process environment.
std::string render_profile(const std::filesystem::path& workspace_root,
                           const std::vector<std::filesystem::path>& extra_readonly_paths);

/// Pure/injectable overload for deterministic cross-platform testing.
std::string render_profile_with_env(const std::filesystem::path& workspace_root,
                                    const std::vector<std::filesystem::path>& extra_readonly_paths,
                                    const SbplEnv& env);

/// Apply the macOS Seatbelt sandbox on Apple targets (unavailable on non-macOS).
sandbox::SandboxAttempt attempt_seatbelt(const std::filesystem::path& workspace_root,
                                         const std::vector<std::filesystem::path>& extra_readonly_paths);

} // namespace marmel::harness::sbpl

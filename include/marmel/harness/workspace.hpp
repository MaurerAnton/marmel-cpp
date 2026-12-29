// SPDX-License-Identifier: AGPL-3.0-only
// Centralized .marmel workspace ownership, log rotation, git repository
// metadata inspection, and git workspace prompt formatting.
// Rust origin: src/harness/workspace.rs.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "marmel/task_id.hpp"

namespace marmel::harness::workspace {

inline constexpr std::string_view MARMEL_DIR = ".marmel";
inline constexpr std::string_view PLAN_FILE = "execution_plan.md";
inline constexpr std::string_view LOG_FILE = "marmel.log";
inline constexpr std::string_view FORCED_PHASE_FILE = "forced_phase.txt";
inline constexpr std::string_view ARCHIVE_DIR = "archive";

class Workspace {
public:
    Workspace() : root_(MARMEL_DIR) {}
    explicit Workspace(std::filesystem::path dir) : root_(std::move(dir)) {}

    static Workspace at(std::filesystem::path dir) { return Workspace(std::move(dir)); }
    /// Create `.marmel` and verify write permissions with a probe file.
    static std::optional<Workspace> create_default(std::string* err_out = nullptr);

    const std::filesystem::path& root() const noexcept { return root_; }
    std::filesystem::path plan_path() const { return root_ / std::string(PLAN_FILE); }
    std::filesystem::path log_path() const { return root_ / std::string(LOG_FILE); }
    std::filesystem::path forced_phase_path() const { return root_ / std::string(FORCED_PHASE_FILE); }
    std::filesystem::path archive_dir() const { return root_ / std::string(ARCHIVE_DIR); }
    std::filesystem::path prompts_dir() const { return root_ / "prompts"; }

    std::optional<std::filesystem::path> prompt_path_for_task(
        std::string_view tid, task_id::TaskIdError* err_out = nullptr) const;

    bool ensure_writable(std::string* err_out = nullptr) const;

private:
    std::filesystem::path root_;
};

std::filesystem::path backup_path(const std::filesystem::path& path, std::uint32_t n);
void rotate_log_file(const std::filesystem::path& path, std::uint64_t max_bytes, std::uint32_t backups);

struct GitWorkspace {
    bool is_git_repo = false;
    std::optional<std::filesystem::path> git_root;
    std::optional<std::filesystem::path> git_dir;
    std::optional<std::string> branch;
    std::optional<std::size_t> worktree_count;
    std::optional<std::filesystem::path> inspected_root;

    bool operator==(const GitWorkspace& o) const = default;
};

GitWorkspace detect_git_workspace(const std::filesystem::path& root);
std::string format_git_prompt_block(const GitWorkspace& git);

} // namespace marmel::harness::workspace

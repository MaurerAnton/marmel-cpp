// SPDX-License-Identifier: AGPL-3.0-only
// Mission phase state machine, atomic on-disk execution plan management,
// deliverable-gated check-off, archival, and completed-plan cleanup.
// Rust origin: src/manager/phase.rs.
#pragma once

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/markers.hpp"

namespace marmel::manager {

inline constexpr std::string_view MARMEL_DIR = ".marmel";
inline constexpr std::string_view PLAN_FILE = "execution_plan.md";
inline constexpr std::string_view ARCHIVE_SUBDIR = "archive";
inline constexpr std::string_view SNAPSHOT_PREFIX = "execution_plan_";
inline constexpr std::string_view LATEST_ARCHIVE_FILE = "execution_plan_archive.md";
inline constexpr std::string_view FORCED_PHASE_FILE = "forced_phase.txt";
inline constexpr std::string_view CREATED_FILES_LOG = ".created_files";
inline constexpr std::string_view LEGACY_TRANSCRIPT_FILE = ".session_transcript.json";

enum class PlanWorkStateKind {
    NoPlan,
    Unfinished,
    Complete,
    Unknown,
};

struct PlanWorkState {
    PlanWorkStateKind kind = PlanWorkStateKind::NoPlan;
    std::vector<std::string> pending_tasks;
    std::string error;

    bool operator==(const PlanWorkState& o) const = default;
};

void set_keep_session(bool keep) noexcept;
bool keep_session() noexcept;

void record_plan_start();
void clear_plan_start();
std::optional<std::chrono::steady_clock::time_point> get_plan_start_instant();
std::optional<std::uint64_t> get_plan_elapsed_secs();
bool was_plan_completed() noexcept;
void clear_plan_completed() noexcept;

std::optional<std::pair<std::filesystem::path, std::filesystem::path>> find_marmel_dir_and_subpath(
    const std::filesystem::path& path);
void record_created_marmel_file(const std::filesystem::path& path);

class Plan {
public:
    Plan();
    explicit Plan(std::filesystem::path marmel_dir);

    static Plan at(std::filesystem::path marmel_dir) { return Plan(std::move(marmel_dir)); }

    const std::filesystem::path& dir() const noexcept { return dir_; }
    std::filesystem::path plan_path() const { return dir_ / std::string(PLAN_FILE); }
    std::filesystem::path archive_dir() const { return dir_ / std::string(ARCHIVE_SUBDIR); }
    std::filesystem::path latest_archive_path() const { return dir_ / std::string(LATEST_ARCHIVE_FILE); }
    std::filesystem::path forced_phase_path() const { return dir_ / std::string(FORCED_PHASE_FILE); }
    std::filesystem::path session_bundle_path() const { return dir_ / "session"; }

    bool exists() const;
    std::optional<std::string> read(std::string* err_out = nullptr) const;
    bool create(std::string_view markdown, std::string* err_out = nullptr) const;

    PlanWorkState work_state() const;
    std::optional<std::vector<std::string>> try_pending_tasks(std::string* err_out = nullptr) const;
    std::optional<std::vector<std::string>> try_all_tasks(std::string* err_out = nullptr) const;
    std::vector<std::string> pending_tasks() const;
    std::vector<std::string> all_tasks() const;
    bool is_complete() const;

    /// Raw check-off mutation (used by tool-call authority & check_plan_on_deliverable).
    bool check_off(std::string_view task_id, std::string* err_out = nullptr) const;

    /// Check off a task ONLY if the resolved MissionMarker is Complete.
    bool check_plan_on_deliverable(const std::optional<markers::MissionMarker>& explicit_marker,
                                   std::string_view deliverable_body,
                                   std::optional<std::string_view> bound_task_id = std::nullopt) const;

    /// Archive completed plan to .marmel/archive/execution_plan_<ts>.md + latest copy.
    /// Returns destination path if archived, nullopt if incomplete or absent.
    std::optional<std::filesystem::path> archive(std::string* err_out = nullptr) const;

    /// Clear plan, latest archive, legacy transcript, and forced_phase.txt.
    void clear() const;

    /// Clean up runtime files on completed plan exit (unless --keep-session is set).
    /// Preserves user-authored files (marmel.toml, skills/, etc.).
    bool cleanup_completed() const;

private:
    std::filesystem::path dir_;
};

} // namespace marmel::manager

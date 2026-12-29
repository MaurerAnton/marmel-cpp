// SPDX-License-Identifier: AGPL-3.0-only
// Mission phase state machine, atomic on-disk execution plan management,
// deliverable-gated check-off, archival, and completed-plan cleanup.
// Rust origin: src/manager/phase.rs.

#include "marmel/manager/phase.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/harness/fs.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/plan_parse.hpp"
#include "marmel/session/session.hpp"
#include "marmel/task_id.hpp"

namespace marmel::manager {
namespace {

struct PlanStartRecord {
    std::chrono::steady_clock::time_point instant;
    std::chrono::system_clock::time_point wall;
};

std::mutex& plan_mutex() {
    static std::mutex mu;
    return mu;
}

std::mutex& state_mutex() {
    static std::mutex mu;
    return mu;
}

std::optional<PlanStartRecord>& plan_started_at_slot() {
    static std::optional<PlanStartRecord> slot;
    return slot;
}

std::optional<std::chrono::steady_clock::time_point>& plan_completed_at_slot() {
    static std::optional<std::chrono::steady_clock::time_point> slot;
    return slot;
}

std::atomic<bool>& plan_was_completed_flag() {
    static std::atomic<bool> flag{false};
    return flag;
}

std::atomic<bool>& keep_session_flag() {
    static std::atomic<bool> flag{false};
    return flag;
}

std::set<std::filesystem::path>& tracked_marmel_files_set() {
    static std::set<std::filesystem::path> files;
    return files;
}

void clear_tracked_marmel_files() {
    std::lock_guard<std::mutex> lock(state_mutex());
    tracked_marmel_files_set().clear();
}

std::set<std::filesystem::path> get_tracked_marmel_files_for(const std::filesystem::path& marmel_dir) {
    std::set<std::filesystem::path> result;
    {
        std::lock_guard<std::mutex> lock(state_mutex());
        auto norm_dir = marmel_dir.lexically_normal();
        for (const auto& p : tracked_marmel_files_set()) {
            auto norm_p = p.lexically_normal();
            auto it = norm_p.begin();
            auto nit = norm_dir.begin();
            bool prefix = true;
            for (; nit != norm_dir.end(); ++nit, ++it) {
                if (it == norm_p.end() || *it != *nit) {
                    prefix = false;
                    break;
                }
            }
            if (prefix) {
                result.insert(p);
            }
        }
    }
    const auto log_file = marmel_dir / std::string(CREATED_FILES_LOG);
    std::ifstream in(log_file);
    if (in.is_open()) {
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            std::string trimmed;
            trimmed.reserve(line.size());
            const auto first_non_ws = line.find_first_not_of(" \t");
            if (first_non_ws == std::string::npos) continue;
            const auto last_non_ws = line.find_last_not_of(" \t");
            trimmed = line.substr(first_non_ws, last_non_ws - first_non_ws + 1);
            for (char& ch : trimmed) {
                if (ch == '\\') ch = '/';
            }
            if (!trimmed.empty()) {
                result.insert(marmel_dir / trimmed);
            }
        }
    }
    return result;
}

void prune_empty_subdirectories(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec);
    if (ec) return;
    for (const auto& entry : it) {
        std::error_code ec_type;
        if (!entry.is_directory(ec_type) || ec_type) continue;
        const auto path = entry.path();
        if (path.filename() == "skills") continue;
        prune_empty_subdirectories(path);
        std::error_code ec_iter;
        std::filesystem::directory_iterator sub(path, ec_iter);
        if (!ec_iter && sub == std::filesystem::directory_iterator{}) {
            std::error_code ec_rm;
            std::filesystem::remove(path, ec_rm);
        }
    }
}

PlanWorkState classify_plan_work(std::string_view content) {
    const auto tasks = plan_parse::parse_tasks(content);
    if (tasks.empty()) {
        if (content.find_first_not_of(" \t\r\n") == std::string_view::npos) {
            return PlanWorkState{PlanWorkStateKind::NoPlan, {}, {}};
        }
        PlanWorkState st;
        st.kind = PlanWorkStateKind::Unknown;
        st.error = "execution plan exists (" + std::to_string(content.size()) +
                   " bytes) but contains no recognised task line";
        return st;
    }
    std::vector<std::string> pending;
    for (const auto& task : tasks) {
        if (task.is_pending()) {
            if (task.task_id.has_value()) {
                pending.push_back(*task.task_id);
            } else {
                pending.push_back(std::string{});
            }
        }
    }
    if (pending.empty()) {
        return PlanWorkState{PlanWorkStateKind::Complete, {}, {}};
    }
    return PlanWorkState{PlanWorkStateKind::Unfinished, std::move(pending), {}};
}

bool completion_of(std::string_view content) {
    return !plan_parse::has_unchecked_box(content) && plan_parse::has_checked_box(content);
}

std::string format_utc_stamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &t);
#else
    gmtime_r(&t, &utc);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf),
                  "%04d%02d%02d_%02d%02d%02d",
                  utc.tm_year + 1900,
                  utc.tm_mon + 1,
                  utc.tm_mday,
                  utc.tm_hour,
                  utc.tm_min,
                  utc.tm_sec);
    return std::string(buf);
}

bool read_file_string(const std::filesystem::path& path, std::string& out, std::string* err_out) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        if (err_out) *err_out = "reading " + path.string() + ": failed to open file";
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) {
        if (err_out) *err_out = "reading " + path.string() + ": I/O read error";
        return false;
    }
    out = ss.str();
    return true;
}

bool deliverable_mentions_task_id(std::string_view deliverable, std::string_view task_id) {
    std::size_t start = 0;
    while (start <= deliverable.size()) {
        const std::size_t nl = deliverable.find('\n', start);
        const std::size_t end = (nl == std::string_view::npos) ? deliverable.size() : nl;
        std::string_view line = deliverable.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (plan_parse::line_matches_task_id(line, task_id)) {
            return true;
        }
        if (nl == std::string_view::npos) break;
        start = nl + 1;
    }
    return false;
}

// Private helpers mirroring Plan::*_unlocked (caller must hold plan_mutex()).
bool read_plan_file_unlocked(const std::filesystem::path& plan_path,
                             std::optional<std::string>& out,
                             std::string* err_out) {
    std::error_code ec;
    if (!std::filesystem::exists(plan_path, ec)) {
        out.reset();
        return true;
    }
    std::string content;
    if (!read_file_string(plan_path, content, err_out)) {
        return false;
    }
    out = std::move(content);
    return true;
}

bool is_plan_complete_unlocked(const std::filesystem::path& plan_path) {
    std::optional<std::string> content;
    std::string err;
    if (!read_plan_file_unlocked(plan_path, content, &err)) {
        async::log_error("manager::phase", "is_complete read error: " + err);
        return false;
    }
    if (!content.has_value()) return false;
    return completion_of(*content);
}

bool snapshot_dest(const std::filesystem::path& archive_dir,
                   std::string_view content,
                   std::filesystem::path& dest_out,
                   bool& reused_out,
                   std::string* err_out) {
    const std::string stamp = format_utc_stamp();
    std::set<std::string> taken;
    std::optional<std::filesystem::path> identical;

    std::error_code ec;
    std::filesystem::directory_iterator it(archive_dir, ec);
    if (!ec) {
        for (const auto& entry : it) {
            const auto path = entry.path();
            const std::string name = path.filename().string();
            if (!name.starts_with(SNAPSHOT_PREFIX) || !name.ends_with(".md")) {
                continue;
            }
            taken.insert(name);
            if (!identical.has_value()) {
                std::error_code ec_file;
                if (entry.is_regular_file(ec_file) && !ec_file) {
                    std::string existing;
                    if (read_file_string(path, existing, nullptr) && existing == content) {
                        identical = path;
                    }
                }
            }
        }
    } else {
        async::log_warn("manager::phase",
                        "could not list archive dir to check snapshot collisions: " +
                            archive_dir.string());
    }

    if (identical.has_value()) {
        dest_out = *identical;
        reused_out = true;
        return true;
    }

    std::string name = std::string(SNAPSHOT_PREFIX) + stamp + ".md";
    std::uint32_t suffix = 1;
    while (taken.count(name) > 0) {
        ++suffix;
        if (suffix > 100000) {
            if (err_out) {
                *err_out = "no free snapshot name for " + stamp + " in " + archive_dir.string();
            }
            return false;
        }
        name = std::string(SNAPSHOT_PREFIX) + stamp + "_" + std::to_string(suffix) + ".md";
    }
    dest_out = archive_dir / name;
    reused_out = false;
    return true;
}

std::optional<std::filesystem::path> write_snapshot_unlocked(const std::filesystem::path& archive_dir,
                                                             std::string_view content,
                                                             std::string* err_out) {
    std::error_code ec;
    std::filesystem::create_directories(archive_dir, ec);
    if (ec) {
        if (err_out) {
            *err_out = "creating " + archive_dir.string() + ": " + ec.message();
        }
        return std::nullopt;
    }
    std::filesystem::path dest;
    bool reused = false;
    if (!snapshot_dest(archive_dir, content, dest, reused, err_out)) {
        return std::nullopt;
    }
    if (reused) {
        async::log_info("manager::phase",
                        "Completed execution plan snapshot already present at " + dest.string());
    } else {
        if (!harness::fs::write_file_atomic(dest, content, err_out)) {
            return std::nullopt;
        }
    }
    return dest;
}

bool preserve_completed_plan_unlocked(const std::filesystem::path& dir) {
    const auto plan_path = dir / std::string(PLAN_FILE);
    std::optional<std::string> content;
    if (!read_plan_file_unlocked(plan_path, content, nullptr)) {
        async::log_error("manager::phase",
                         "active plan could not be read before create_plan replaced it");
        return true;
    }
    if (!content.has_value() || !completion_of(*content)) {
        return true;
    }
    std::string err;
    const auto dest = write_snapshot_unlocked(dir / std::string(ARCHIVE_SUBDIR), *content, &err);
    if (!dest.has_value()) {
        async::log_error("manager::phase", "preserving completed plan snapshot failed: " + err);
        return false;
    }
    const auto latest = dir / std::string(LATEST_ARCHIVE_FILE);
    std::string latest_err;
    if (!harness::fs::write_file_atomic(latest, *content, &latest_err)) {
        async::log_warn("manager::phase",
                        "latest archive copy could not be refreshed: " + latest_err);
    }
    async::log_warn("manager::phase",
                    "Completed execution plan snapshotted to " + dest->string() +
                        " before create_plan replaced active plan");
    return true;
}

void sweep_session_state(const std::filesystem::path& dir) {
    session::clear_capture();
    std::error_code ec;
    const auto transcript = dir / std::string(LEGACY_TRANSCRIPT_FILE);
    if (std::filesystem::exists(transcript, ec)) {
        async::log_warn("manager::phase", "deleting superseded manager journal at " + transcript.string());
        std::filesystem::remove(transcript, ec);
    }
    const auto ui_journal = dir / ".ui_transcript.json";
    if (std::filesystem::exists(ui_journal, ec)) {
        async::log_warn("manager::phase", "deleting superseded UI journal at " + ui_journal.string());
        std::filesystem::remove(ui_journal, ec);
    }
    const auto bundle = dir / "session";
    if (std::filesystem::exists(bundle, ec)) {
        async::log_warn("manager::phase", "deleting session bundle at " + bundle.string());
        std::error_code rm_ec;
        std::filesystem::remove_all(bundle, rm_ec);
        if (rm_ec) {
            async::log_warn("manager::phase",
                            "session bundle could not be deleted: " + rm_ec.message());
        }
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Process-global phase tracking
// ---------------------------------------------------------------------------

void set_keep_session(bool keep) noexcept {
    keep_session_flag().store(keep, std::memory_order_seq_cst);
}

bool keep_session() noexcept {
    return keep_session_flag().load(std::memory_order_seq_cst);
}

void record_plan_start() {
    std::lock_guard<std::mutex> lock(state_mutex());
    plan_started_at_slot() = PlanStartRecord{
        std::chrono::steady_clock::now(),
        std::chrono::system_clock::now(),
    };
    plan_completed_at_slot().reset();
    plan_was_completed_flag().store(false, std::memory_order_seq_cst);
}

void clear_plan_start() {
    {
        std::lock_guard<std::mutex> lock(state_mutex());
        plan_started_at_slot().reset();
        plan_completed_at_slot().reset();
    }
    plan_was_completed_flag().store(false, std::memory_order_seq_cst);
    clear_tracked_marmel_files();
}

std::optional<std::chrono::steady_clock::time_point> get_plan_start_instant() {
    {
        std::lock_guard<std::mutex> lock(state_mutex());
        if (plan_started_at_slot().has_value()) {
            return plan_started_at_slot()->instant;
        }
    }
    // Fallback to disk metadata of ./.marmel/execution_plan.md
    const auto plan_path = std::filesystem::path(MARMEL_DIR) / std::string(PLAN_FILE);
    std::error_code ec;
    if (!std::filesystem::exists(plan_path, ec)) {
        return std::nullopt;
    }
    auto ftime = std::filesystem::last_write_time(plan_path, ec);
    if (ec) return std::nullopt;
    const auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        ftime - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    const auto now_wall = std::chrono::system_clock::now();
    const auto now_steady = std::chrono::steady_clock::now();
    if (sctp >= now_wall) {
        return now_steady;
    }
    const auto age = std::chrono::duration_cast<std::chrono::steady_clock::duration>(now_wall - sctp);
    if (age <= now_steady.time_since_epoch()) {
        return now_steady - age;
    }
    return now_steady;
}

std::optional<std::uint64_t> get_plan_elapsed_secs() {
    const auto start = get_plan_start_instant();
    if (!start.has_value()) {
        return std::nullopt;
    }
    // Prefer plan_completed if completed, else now
    std::optional<std::chrono::steady_clock::time_point> end;
    {
        std::lock_guard<std::mutex> lock(state_mutex());
        end = plan_completed_at_slot();
    }
    const auto e = end.value_or(std::chrono::steady_clock::now());
    if (e <= *start) {
        return static_cast<std::uint64_t>(0);
    }
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(e - *start).count());
}

bool was_plan_completed() noexcept {
    return plan_was_completed_flag().load(std::memory_order_seq_cst);
}

void clear_plan_completed() noexcept {
    plan_was_completed_flag().store(false, std::memory_order_seq_cst);
    std::lock_guard<std::mutex> lock(state_mutex());
    plan_completed_at_slot().reset();
}

std::optional<std::pair<std::filesystem::path, std::filesystem::path>> find_marmel_dir_and_subpath(
    const std::filesystem::path& path) {
    std::vector<std::filesystem::path> comps;
    const auto norm = path.lexically_normal();
    for (const auto& comp : norm) {
        comps.push_back(comp);
    }
    for (std::size_t i = comps.size(); i > 0; --i) {
        if (comps[i - 1].string() == MARMEL_DIR) {
            std::filesystem::path dir;
            for (std::size_t j = 0; j <= i - 1; ++j) {
                dir /= comps[j];
            }
            std::filesystem::path subpath;
            for (std::size_t j = i; j < comps.size(); ++j) {
                subpath /= comps[j];
            }
            if (!subpath.empty()) {
                return std::make_pair(dir, subpath);
            }
            return std::nullopt;
        }
    }
    return std::nullopt;
}

void record_created_marmel_file(const std::filesystem::path& path) {
    const auto found = find_marmel_dir_and_subpath(path);
    if (!found.has_value()) return;
    const auto& marmel_dir = found->first;
    const auto& rel_subpath = found->second;
    const std::string rel_str = rel_subpath.generic_string();
    if (rel_str == PLAN_FILE || rel_str == CREATED_FILES_LOG ||
        rel_str == FORCED_PHASE_FILE || rel_str == LATEST_ARCHIVE_FILE) {
        return;
    }
    const auto full_path = (marmel_dir / rel_subpath).lexically_normal();
    bool inserted = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex());
        inserted = tracked_marmel_files_set().insert(full_path).second;
    }
    if (inserted) {
        const auto log_file = marmel_dir / std::string(CREATED_FILES_LOG);
        std::ofstream out(log_file, std::ios::app);
        if (out.is_open()) {
            out << rel_subpath.string() << '\n';
        }
    }
}

// ---------------------------------------------------------------------------
// Plan
// ---------------------------------------------------------------------------

Plan::Plan() : dir_(harness::get_workspace_root() / std::string(MARMEL_DIR)) {}

Plan::Plan(std::filesystem::path marmel_dir) : dir_(std::move(marmel_dir)) {}

bool Plan::exists() const {
    std::error_code ec;
    return std::filesystem::exists(plan_path(), ec);
}

std::optional<std::string> Plan::read(std::string* err_out) const {
    std::lock_guard<std::mutex> lock(plan_mutex());
    if (err_out) err_out->clear();
    std::optional<std::string> out;
    if (!read_plan_file_unlocked(plan_path(), out, err_out)) {
        return std::nullopt;
    }
    return out;
}

bool Plan::create(std::string_view markdown, std::string* err_out) const {
    std::lock_guard<std::mutex> lock(plan_mutex());
    if (err_out) err_out->clear();
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    if (ec) {
        if (err_out) *err_out = "creating " + dir_.string() + ": " + ec.message();
        return false;
    }

    if (!preserve_completed_plan_unlocked(dir_)) {
        if (err_out) *err_out = "preserving completed plan before overwrite failed";
        return false;
    }

    std::string content = plan_parse::normalize_newlines(markdown);
    if (!content.empty() && content.back() != '\n') {
        content.push_back('\n');
    }

    if (!harness::fs::write_file_atomic(plan_path(), content, err_out)) {
        return false;
    }
    record_plan_start();
    clear_tracked_marmel_files();
    const auto created_log = dir_ / std::string(CREATED_FILES_LOG);
    std::error_code rm_ec;
    if (std::filesystem::exists(created_log, rm_ec)) {
        std::filesystem::remove(created_log, rm_ec);
    }
    async::log_info("manager::phase", "Execution plan created at " + plan_path().string());
    return true;
}

PlanWorkState Plan::work_state() const {
    std::lock_guard<std::mutex> lock(plan_mutex());
    std::optional<std::string> content;
    std::string err;
    if (!read_plan_file_unlocked(plan_path(), content, &err)) {
        PlanWorkState st;
        st.kind = PlanWorkStateKind::Unknown;
        st.error = "execution plan at " + plan_path().string() + " could not be read: " + err;
        async::log_warn("manager::phase", st.error);
        return st;
    }
    if (!content.has_value()) {
        return PlanWorkState{PlanWorkStateKind::NoPlan, {}, {}};
    }
    return classify_plan_work(*content);
}

std::optional<std::vector<std::string>> Plan::try_pending_tasks(std::string* err_out) const {
    std::lock_guard<std::mutex> lock(plan_mutex());
    if (err_out) err_out->clear();
    std::optional<std::string> content;
    if (!read_plan_file_unlocked(plan_path(), content, err_out)) {
        if (err_out) {
            *err_out = "pending tasks are UNKNOWN (not 'complete'): execution plan at " +
                       plan_path().string() + " could not be read: " + *err_out;
        }
        return std::nullopt;
    }
    if (!content.has_value()) {
        return std::vector<std::string>{};
    }
    return plan_parse::unchecked_task_ids(*content);
}

std::optional<std::vector<std::string>> Plan::try_all_tasks(std::string* err_out) const {
    std::lock_guard<std::mutex> lock(plan_mutex());
    if (err_out) err_out->clear();
    std::optional<std::string> content;
    if (!read_plan_file_unlocked(plan_path(), content, err_out)) {
        if (err_out) {
            *err_out = "plan task ids are UNKNOWN (not 'complete'): execution plan at " +
                       plan_path().string() + " could not be read: " + *err_out;
        }
        return std::nullopt;
    }
    if (!content.has_value()) {
        return std::vector<std::string>{};
    }
    return plan_parse::all_task_ids(*content);
}

std::vector<std::string> Plan::pending_tasks() const {
    std::string err;
    auto res = try_pending_tasks(&err);
    if (res.has_value()) return *res;
    async::log_error("manager::phase", "Plan::pending_tasks error: " + err);
    return {};
}

std::vector<std::string> Plan::all_tasks() const {
    std::string err;
    auto res = try_all_tasks(&err);
    if (res.has_value()) return *res;
    async::log_error("manager::phase", "Plan::all_tasks error: " + err);
    return {};
}

bool Plan::is_complete() const {
    std::lock_guard<std::mutex> lock(plan_mutex());
    return is_plan_complete_unlocked(plan_path());
}

bool Plan::check_off(std::string_view task_id, std::string* err_out) const {
    std::lock_guard<std::mutex> lock(plan_mutex());
    if (err_out) err_out->clear();
    std::optional<std::string> content;
    if (!read_plan_file_unlocked(plan_path(), content, err_out)) {
        return false;
    }
    if (!content.has_value()) {
        async::log_warn("manager::phase",
                        "check_off(" + std::string(task_id) + "): no active plan file on disk");
        return false;
    }
    const std::string_view clean_tid = task_id::normalize_task_id_ref(task_id);
    auto [updated, flipped] = plan_parse::check_off_content(*content, clean_tid);
    if (!flipped) {
        async::log_warn("manager::phase",
                        "check_off(" + std::string(task_id) + "): task id not found or already checked");
        return false;
    }
    if (!harness::fs::write_file_atomic(plan_path(), updated, err_out)) {
        return false;
    }
    const bool complete = is_plan_complete_unlocked(plan_path());
    async::log_info("manager::phase", "Plan task [" + std::string(task_id) + "] checked off");
    if (complete) {
        {
            std::lock_guard<std::mutex> slock(state_mutex());
            plan_was_completed_flag().store(true, std::memory_order_seq_cst);
            if (!plan_completed_at_slot().has_value()) {
                plan_completed_at_slot() = std::chrono::steady_clock::now();
            }
        }
        // Best-effort completion snapshot to .marmel/archive/
        std::string snap_err;
        const auto snap_dest = write_snapshot_unlocked(dir_ / std::string(ARCHIVE_SUBDIR), updated, &snap_err);
        if (!snap_dest.has_value()) {
            async::log_error("manager::phase",
                             "check_off: completion snapshot failed: " + snap_err);
        } else {
            std::string latest_err;
            if (!harness::fs::write_file_atomic(latest_archive_path(), updated, &latest_err)) {
                async::log_warn("manager::phase",
                                "latest archive copy could not be refreshed: " + latest_err);
            }
            async::log_info("manager::phase",
                            "Auto-saved completed execution plan snapshot to " + snap_dest->string());
        }
    }
    return true;
}

bool Plan::check_plan_on_deliverable(const std::optional<markers::MissionMarker>& explicit_marker,
                                     std::string_view deliverable_body,
                                     std::optional<std::string_view> bound_task_id) const {
    const auto resolved = markers::MissionMarker::resolve(explicit_marker, deliverable_body);
    if (!resolved.has_value()) {
        async::log_warn("manager::phase",
                        "check_plan_on_deliverable: no terminal marker found in deliverable");
        return false;
    }
    if (!resolved->is_complete()) {
        async::log_warn("manager::phase",
                        "check_plan_on_deliverable: marker is not complete: " + resolved->label());
        return false;
    }

    std::optional<std::string> bound;
    if (bound_task_id.has_value()) {
        const std::string_view norm = task_id::normalize_task_id_ref(*bound_task_id);
        if (!norm.empty()) {
            bound = std::string(norm);
        }
    }

    const std::optional<std::string>& marker_id = resolved->task_id;
    const bool derived_from_body = !explicit_marker.has_value() && !bound.has_value();

    std::string tid;
    if (bound.has_value()) {
        tid = *bound;
    } else if (marker_id.has_value() && !marker_id->empty()) {
        tid = *marker_id;
    } else {
        async::log_warn("manager::phase",
                        "check_plan_on_deliverable: no task_id resolved from marker");
        return false;
    }

    if (bound.has_value() && marker_id.has_value() && !marker_id->empty() &&
        !plan_parse::task_id_eq(*bound, *marker_id)) {
        async::log_warn("manager::phase",
                        "check_plan_on_deliverable: bound task id [" + *bound +
                            "] disagrees with marker id [" + *marker_id + "]");
        return false;
    }

    if (derived_from_body && !deliverable_mentions_task_id(deliverable_body, tid)) {
        async::log_warn("manager::phase",
                        "check_plan_on_deliverable: refusing check-off of [" + tid +
                            "] - id not mentioned as task-id token in deliverable");
        return false;
    }

    return check_off(tid, nullptr);
}

std::optional<std::filesystem::path> Plan::archive(std::string* err_out) const {
    std::lock_guard<std::mutex> lock(plan_mutex());
    if (err_out) err_out->clear();
    if (!is_plan_complete_unlocked(plan_path())) {
        async::log_warn("manager::phase",
                        "Plan archive skipped: plan is incomplete or missing");
        return std::nullopt;
    }
    std::optional<std::string> content;
    if (!read_plan_file_unlocked(plan_path(), content, err_out)) {
        return std::nullopt;
    }
    if (!content.has_value()) {
        async::log_warn("manager::phase", "Plan archive skipped: plan file does not exist");
        return std::nullopt;
    }

    const auto dest = write_snapshot_unlocked(archive_dir(), *content, err_out);
    if (!dest.has_value()) {
        return std::nullopt;
    }

    if (!harness::fs::write_file_atomic(latest_archive_path(), *content, err_out)) {
        return std::nullopt;
    }

    std::error_code ec;
    std::filesystem::remove(plan_path(), ec);
    if (ec) {
        if (err_out) *err_out = "removing " + plan_path().string() + ": " + ec.message();
        return std::nullopt;
    }

    sweep_session_state(dir_);
    clear_plan_start();
    async::log_warn("manager::phase",
                    "Execution plan completed and ARCHIVED to " + dest->string());
    return dest;
}

void Plan::clear() const {
    std::lock_guard<std::mutex> lock(plan_mutex());
    std::error_code ec;
    const auto path = plan_path();
    if (std::filesystem::exists(path, ec)) {
        async::log_warn("manager::phase", "Plan::clear: deleting active plan file at " + path.string());
        std::filesystem::remove(path, ec);
    }
    const auto archive_file = latest_archive_path();
    if (std::filesystem::exists(archive_file, ec)) {
        async::log_warn("manager::phase", "Plan::clear: deleting archive plan file at " + archive_file.string());
        std::filesystem::remove(archive_file, ec);
    }
    const auto forced = forced_phase_path();
    if (std::filesystem::exists(forced, ec)) {
        async::log_warn("manager::phase", "Plan::clear: deleting forced phase file at " + forced.string());
        std::filesystem::remove(forced, ec);
    }
    const auto created_log = dir_ / std::string(CREATED_FILES_LOG);
    if (std::filesystem::exists(created_log, ec)) {
        std::filesystem::remove(created_log, ec);
    }
    clear_tracked_marmel_files();
    sweep_session_state(dir_);
    async::log_warn("manager::phase", "Execution plan CLEARED from disk (all plan files deleted).");
}

bool Plan::cleanup_completed() const {
    std::lock_guard<std::mutex> lock(plan_mutex());
    if (keep_session()) {
        async::log_info("manager::phase", "Plan cleanup skipped: --keep-session requested.");
        return false;
    }
    std::error_code ec;
    if (std::filesystem::exists(plan_path(), ec)) {
        if (!is_plan_complete_unlocked(plan_path())) {
            async::log_debug("manager::phase", "Plan cleanup skipped: plan on disk is not completed.");
            return false;
        }
    } else if (!was_plan_completed()) {
        async::log_debug("manager::phase", "Plan cleanup skipped: plan is not completed.");
        return false;
    }
    if (!std::filesystem::exists(dir_, ec)) {
        return false;
    }

    auto remove_quiet = [](const std::filesystem::path& p) {
        std::error_code rm_ec;
        if (std::filesystem::exists(p, rm_ec)) {
            std::filesystem::remove(p, rm_ec);
        }
    };
    auto remove_all_quiet = [](const std::filesystem::path& p) {
        std::error_code rm_ec;
        if (std::filesystem::exists(p, rm_ec)) {
            std::filesystem::remove_all(p, rm_ec);
        }
    };

    remove_quiet(plan_path());
    remove_quiet(latest_archive_path());
    remove_quiet(forced_phase_path());
    remove_quiet(dir_ / std::string(LEGACY_TRANSCRIPT_FILE));
    remove_quiet(dir_ / ".ui_transcript.json");
    remove_all_quiet(session_bundle_path());
    remove_all_quiet(dir_ / "prompts");
    remove_all_quiet(archive_dir());
    remove_all_quiet(dir_ / "research");
    remove_all_quiet(dir_ / "tmp");

    const auto tracked = get_tracked_marmel_files_for(dir_);
    for (const auto& fp : tracked) {
        std::error_code f_ec;
        if (std::filesystem::exists(fp, f_ec) && std::filesystem::is_regular_file(fp, f_ec)) {
            std::filesystem::remove(fp, f_ec);
        }
    }
    remove_quiet(dir_ / std::string(CREATED_FILES_LOG));
    {
        std::lock_guard<std::mutex> slock(state_mutex());
        auto& set_ref = tracked_marmel_files_set();
        auto norm_dir = dir_.lexically_normal();
        for (auto it = set_ref.begin(); it != set_ref.end();) {
            auto norm_p = it->lexically_normal();
            auto pit = norm_p.begin();
            auto nit = norm_dir.begin();
            bool prefix = true;
            for (; nit != norm_dir.end(); ++nit, ++pit) {
                if (pit == norm_p.end() || *pit != *nit) {
                    prefix = false;
                    break;
                }
            }
            if (prefix) {
                it = set_ref.erase(it);
            } else {
                ++it;
            }
        }
    }

    {
        std::error_code iter_ec;
        std::filesystem::directory_iterator it(dir_, iter_ec);
        if (!iter_ec) {
            for (const auto& entry : it) {
                const auto p = entry.path();
                const std::string name = p.filename().string();
                const bool is_log = (name == "marmel.log") ||
                                    (name.rfind("marmel.log.", 0) == 0) ||
                                    (name == "debug.log");
                const bool is_tmp = (!name.empty() && name.front() == '.') &&
                                    (name.find(".tmp") != std::string::npos);
                std::error_code f_ec;
                if ((is_log || is_tmp) && std::filesystem::is_regular_file(p, f_ec)) {
                    std::filesystem::remove(p, f_ec);
                }
            }
        }
    }

    prune_empty_subdirectories(dir_);
    session::clear_capture();
    clear_plan_start();

    std::error_code iter_ec;
    std::filesystem::directory_iterator it(dir_, iter_ec);
    if (!iter_ec && it == std::filesystem::directory_iterator{}) {
        std::error_code rm_ec;
        std::filesystem::remove(dir_, rm_ec);
        async::log_info("manager::phase",
                        "Plan completed: cleaned up runtime directory " + dir_.string());
    } else {
        async::log_info("manager::phase",
                        "Plan completed: cleaned up runtime files in " + dir_.string() +
                            "; preserving user files");
    }
    return true;
}

} // namespace marmel::manager

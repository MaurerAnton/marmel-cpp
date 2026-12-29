// SPDX-License-Identifier: AGPL-3.0-only
// Atomic manifest-last session bundle committer, diff cache, commit lock,
// orphan cleanup, and panic/signal manifest ending rewrite.
// Rust origin: src/session/commit.rs.

#include "marmel/session/session.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "marmel/async_util.hpp"
#include "marmel/harness/fs.hpp"
#include "marmel/json.hpp"

namespace marmel::session {

namespace {

std::mutex& last_commit_mutex() {
    static std::mutex mu;
    return mu;
}

std::optional<LastCommit>& last_commit_storage() {
    static std::optional<LastCommit> slot;
    return slot;
}

std::atomic<bool> SIZE_CEILING_WARNED{false};

std::uint32_t current_pid_u32() noexcept {
#ifdef _WIN32
    return static_cast<std::uint32_t>(_getpid());
#else
    return static_cast<std::uint32_t>(::getpid());
#endif
}

bool is_valid_utf8(std::string_view s) noexcept {
    const auto* bytes = reinterpret_cast<const unsigned char*>(s.data());
    const std::size_t n = s.size();
    std::size_t i = 0;
    while (i < n) {
        const unsigned char b0 = bytes[i];
        if (b0 <= 0x7F) {
            ++i;
        } else if ((b0 & 0xE0) == 0xC0) {
            if (i + 1 >= n) return false;
            const unsigned char b1 = bytes[i + 1];
            if ((b1 & 0xC0) != 0x80) return false;
            const std::uint32_t cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
            if (cp < 0x80) return false;
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0) {
            if (i + 2 >= n) return false;
            const unsigned char b1 = bytes[i + 1];
            const unsigned char b2 = bytes[i + 2];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            const std::uint32_t cp =
                ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0) {
            if (i + 3 >= n) return false;
            const unsigned char b1 = bytes[i + 1];
            const unsigned char b2 = bytes[i + 2];
            const unsigned char b3 = bytes[i + 3];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) {
                return false;
            }
            const std::uint32_t cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) |
                                     ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

bool parse_u32_strict(std::string_view s, std::uint32_t& out) noexcept {
    if (s.empty()) {
        return false;
    }
    std::uint64_t val = 0;
    for (char ch : s) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        val = val * 10 + static_cast<std::uint64_t>(ch - '0');
        if (val > 0xFFFFFFFFULL) {
            return false;
        }
    }
    out = static_cast<std::uint32_t>(val);
    return true;
}

SectionHeader make_header(std::string_view session_id,
                          SectionKind kind,
                          const TimePoint& now) {
    SectionHeader h;
    h.format_version = FORMAT_VERSION;
    h.schema_version = SCHEMA_VERSION;
    h.session_id = std::string(session_id);
    h.kind = kind;
    h.saved_wall = now.wall;
    h.saved_elapsed_secs = now.elapsed_secs;
    h.member_count = 1;
    h.member_index = 0;
    return h;
}

struct MemberBytes {
    std::string rel_path;
    SectionKind kind = SectionKind::Manager;
    std::string bytes;
    std::uint64_t byte_len = 0;
    std::uint64_t fingerprint = 0;
    TimePoint saved;
};

std::optional<std::string> serialize_pretty(const Json& value, std::string* err_out) {
    try {
        return value.dump_pretty(2);
    } catch (const std::exception& ex) {
        if (err_out) {
            *err_out = ex.what();
        }
        return std::nullopt;
    }
}

std::optional<MemberBytes> make_member(std::string rel_path,
                                       SectionKind kind,
                                       const TimePoint& saved,
                                       const Json& value,
                                       std::string* err_out) {
    auto serialized = serialize_pretty(value, err_out);
    if (!serialized.has_value()) {
        return std::nullopt;
    }
    MemberBytes m;
    m.rel_path = std::move(rel_path);
    m.kind = kind;
    m.byte_len = static_cast<std::uint64_t>(serialized->size());
    m.fingerprint = fingerprint(*serialized);
    m.bytes = std::move(*serialized);
    m.saved = saved;
    return m;
}

std::optional<CommitError> check_time_points(const CapturePayload& payload) {
    std::vector<std::string> offenders;
    std::vector<std::string> negatives;

    auto check = [&](const std::string& site, const char* field, const TimePoint& point) {
        const double value = point.elapsed_secs;
        std::string named = site + " " + field + " elapsed_secs = ";
        if (std::isnan(value)) {
            named += "NaN";
        } else if (std::isinf(value)) {
            named += (value > 0 ? "inf" : "-inf");
        } else {
            named += std::to_string(value);
        }
        if (!std::isfinite(value)) {
            offenders.push_back(std::move(named));
        } else if (value < 0.0) {
            negatives.push_back(std::move(named));
        }
    };

    for (const auto& worker : payload.workers) {
        const std::string member = worker_rel_path(worker.worker_key);
        check(member, "started", worker.started);
        if (worker.completed.has_value()) {
            check(member, "completed", *worker.completed);
        }
        if (worker.last_activity.has_value()) {
            check(member, "last_activity", *worker.last_activity);
        }
    }

    if (payload.ui.has_value()) {
        const UiSection& ui = *payload.ui;
        for (const auto& panel : ui.subagent_panels) {
            const std::string site = std::string(UI_FILE) + " subagent " + panel.name;
            if (panel.started_at.has_value()) {
                check(site, "started_at", *panel.started_at);
            }
            if (panel.last_activity_at.has_value()) {
                check(site, "last_activity_at", *panel.last_activity_at);
            }
        }
        if (ui.plan_start.has_value()) {
            check(std::string(UI_FILE), "plan_start", *ui.plan_start);
        }
        if (ui.plan_completed.has_value()) {
            check(std::string(UI_FILE), "plan_completed", *ui.plan_completed);
        }
        if (ui.abort_armed_at.has_value()) {
            check(std::string(UI_FILE), "abort_armed_at", *ui.abort_armed_at);
        }
    }

    for (const auto& negative : negatives) {
        async::log_warn(
            "session::commit",
            "session commit: " + negative +
                " is a negative monotonic offset; it is written verbatim (§7.1 C1–C4: the "
                "committer does not validate sections) so the loader can refuse it by name "
                "(§5.6) — it is never defaulted to now");
    }

    if (offenders.empty()) {
        return std::nullopt;
    }

    std::string joined;
    for (std::size_t i = 0; i < offenders.size(); ++i) {
        if (i > 0) {
            joined += "; ";
        }
        joined += offenders[i];
    }
    const std::string detail =
        "A §5.6: " + joined +
        " carry a non-finite monotonic offset — NaN/±infinity cannot become a JSON number "
        "(serde_json writes `null`, a silent default), so the commit is refused before C1: "
        "nothing was written, the bundle is untouched, and the value is never defaulted to now";
    async::log_warn("session::commit", "session commit refused before any write: " + detail);
    return CommitError{CommitErrorKind::Serialize, {}, detail};
}

std::optional<std::vector<MemberBytes>> assemble_members(std::string_view session_id,
                                                         const CapturePayload& payload,
                                                         CommitError* err_out) {
    if (auto clock_err = check_time_points(payload)) {
        if (err_out) {
            *err_out = std::move(*clock_err);
        }
        return std::nullopt;
    }

    std::vector<MemberBytes> members;
    members.reserve(payload.workers.size() + 2);

    const TimePoint saved = TimePoint::now();

    std::vector<const WorkerSection*> sorted_workers;
    sorted_workers.reserve(payload.workers.size());
    for (const auto& w : payload.workers) {
        sorted_workers.push_back(&w);
    }
    std::sort(sorted_workers.begin(), sorted_workers.end(),
              [](const WorkerSection* a, const WorkerSection* b) {
                  return worker_rel_path(a->worker_key) < worker_rel_path(b->worker_key);
              });

    for (const WorkerSection* worker : sorted_workers) {
        WorkerFile frame;
        frame.header = make_header(session_id, SectionKind::Worker, saved);
        frame.section = *worker;
        std::string ser_err;
        auto m = make_member(worker_rel_path(worker->worker_key), SectionKind::Worker, saved,
                             to_json(frame), &ser_err);
        if (!m.has_value()) {
            if (err_out) {
                *err_out = CommitError{
                    CommitErrorKind::Serialize,
                    {},
                    "serializing bundle member failed: " + ser_err,
                };
            }
            return std::nullopt;
        }
        members.push_back(std::move(*m));
    }

    if (payload.ui.has_value()) {
        UiFile frame;
        frame.header = make_header(session_id, SectionKind::Ui, saved);
        frame.section = *payload.ui;
        std::string ser_err;
        auto m = make_member(std::string(UI_FILE), SectionKind::Ui, saved, to_json(frame),
                             &ser_err);
        if (!m.has_value()) {
            if (err_out) {
                *err_out = CommitError{
                    CommitErrorKind::Serialize,
                    {},
                    "serializing bundle member failed: " + ser_err,
                };
            }
            return std::nullopt;
        }
        members.push_back(std::move(*m));
    }

    {
        ManagerFile frame;
        frame.header = make_header(session_id, SectionKind::Manager, saved);
        frame.section = payload.manager;
        std::string ser_err;
        auto m = make_member(std::string(MANAGER_FILE), SectionKind::Manager, saved,
                             to_json(frame), &ser_err);
        if (!m.has_value()) {
            if (err_out) {
                *err_out = CommitError{
                    CommitErrorKind::Serialize,
                    {},
                    "serializing bundle member failed: " + ser_err,
                };
            }
            return std::nullopt;
        }
        members.push_back(std::move(*m));
    }

    return members;
}

using MemberCacheMap = std::map<std::string, std::tuple<std::uint64_t, std::uint64_t, std::string>>;

MemberCacheMap previous_members(const std::filesystem::path& bundle, std::string_view session_id) {
    std::lock_guard<std::mutex> lock(last_commit_mutex());
    const auto& slot = last_commit_storage();
    if (slot.has_value() && slot->bundle == bundle && slot->session_id == session_id) {
        return slot->members;
    }
    return {};
}

std::optional<CommitError> ensure_parent_dir(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path dir = path.parent_path();
    if (dir.empty()) {
        dir = ".";
    }
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return CommitError{CommitErrorKind::Io, dir, ec.message()};
    }
    return std::nullopt;
}

void remove_orphan(const std::filesystem::path& path, std::size_t& removed) {
    std::error_code ec;
    const bool existed = std::filesystem::exists(path, ec);
    if (ec) {
        async::log_warn("session::commit",
                        "session commit sweep: cannot remove " + path.string() + ": " +
                            ec.message());
        return;
    }
    if (!existed) {
        return;
    }
    std::filesystem::remove(path, ec);
    if (ec) {
        async::log_warn("session::commit",
                        "session commit sweep: cannot remove " + path.string() + ": " +
                            ec.message());
        return;
    }
    ++removed;
}

std::size_t sweep_orphans(const std::filesystem::path& bundle, const Manifest& manifest) {
    std::set<std::string> listed;
    for (const auto& m : manifest.members) {
        listed.insert(m.rel_path);
    }

    const std::uint32_t pid = current_pid_u32();
    std::size_t removed = 0;

    const std::filesystem::path workers_dir = bundle / std::string(WORKERS_DIR_NAME);
    {
        std::error_code ec;
        if (std::filesystem::exists(workers_dir, ec) && !ec) {
            std::filesystem::directory_iterator it(workers_dir, ec);
            if (ec) {
                async::log_warn("session::commit",
                                "session commit sweep: cannot read " + workers_dir.string() +
                                    ": " + ec.message());
            } else {
                const std::filesystem::directory_iterator end;
                for (; it != end; it.increment(ec)) {
                    if (ec) {
                        break;
                    }
                    const std::string name = it->path().filename().string();
                    if (!name.empty() && name[0] == '.') {
                        if (is_stale_staging_name(name, pid)) {
                            remove_orphan(it->path(), removed);
                        }
                        continue;
                    }
                    const std::string rel = std::string(WORKERS_DIR_NAME) + "/" + name;
                    const bool ends_json = name.size() >= 5 &&
                                           name.compare(name.size() - 5, 5, ".json") == 0;
                    if (ends_json && listed.find(rel) == listed.end()) {
                        remove_orphan(it->path(), removed);
                    }
                }
            }
        }
    }

    {
        std::error_code ec;
        if (std::filesystem::exists(bundle, ec) && !ec) {
            std::filesystem::directory_iterator it(bundle, ec);
            if (ec) {
                async::log_warn("session::commit",
                                "session commit sweep: cannot read " + bundle.string() + ": " +
                                    ec.message());
            } else {
                const std::filesystem::directory_iterator end;
                for (; it != end; it.increment(ec)) {
                    if (ec) {
                        break;
                    }
                    const std::string name = it->path().filename().string();
                    if (is_stale_staging_name(name, pid)) {
                        remove_orphan(it->path(), removed);
                    }
                }
            }
        }
    }

    return removed;
}

} // namespace

// ---------------------------------------------------------------------------
// Paths and key escaping
// ---------------------------------------------------------------------------

std::filesystem::path manifest_path(const std::filesystem::path& bundle) {
    return bundle / std::string(MANIFEST_FILE);
}

std::filesystem::path manager_path(const std::filesystem::path& bundle) {
    return bundle / std::string(MANAGER_FILE);
}

std::filesystem::path ui_path(const std::filesystem::path& bundle) {
    return bundle / std::string(UI_FILE);
}

std::filesystem::path worker_path(const std::filesystem::path& bundle, std::string_view worker_key) {
    return bundle / std::string(WORKERS_DIR_NAME) / (percent_escape_key(worker_key) + ".json");
}

std::string worker_rel_path(std::string_view worker_key) {
    return std::string(WORKERS_DIR_NAME) + "/" + percent_escape_key(worker_key) + ".json";
}

std::string percent_escape_key(std::string_view worker_key) {
    std::string out;
    out.reserve(worker_key.size());
    for (char ch : worker_key) {
        switch (ch) {
            case '%':
                out += "%25";
                break;
            case '#':
                out += "%23";
                break;
            case '/':
                out += "%2F";
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
    return out;
}

std::optional<std::string> percent_unescape(std::string_view escaped, Refusal* refusal_out) {
    std::string out;
    out.reserve(escaped.size());
    std::size_t i = 0;
    while (i < escaped.size()) {
        const unsigned char b = static_cast<unsigned char>(escaped[i]);
        if (b == '%') {
            if (i + 2 >= escaped.size()) {
                if (refusal_out) {
                    *refusal_out = Refusal::make(
                        RefusalCode::Json,
                        "truncated %-escape in member name \"" + std::string(escaped) + "\"");
                }
                return std::nullopt;
            }
            const unsigned char hi = static_cast<unsigned char>(escaped[i + 1]);
            const unsigned char lo = static_cast<unsigned char>(escaped[i + 2]);
            auto hex_val = [](unsigned char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return -1;
            };
            const int hi_val = hex_val(hi);
            const int lo_val = hex_val(lo);
            if (hi_val < 0 || lo_val < 0) {
                if (refusal_out) {
                    *refusal_out = Refusal::make(
                        RefusalCode::Json,
                        "invalid %-escape \"" + std::string(escaped.substr(i, 3)) +
                            "\" in member name \"" + std::string(escaped) + "\"");
                }
                return std::nullopt;
            }
            out.push_back(static_cast<char>((hi_val << 4) | lo_val));
            i += 3;
        } else {
            out.push_back(static_cast<char>(b));
            ++i;
        }
    }
    if (!is_valid_utf8(out)) {
        if (refusal_out) {
            *refusal_out = Refusal::make(
                RefusalCode::Json,
                "member name \"" + std::string(escaped) + "\" does not decode to UTF-8");
        }
        return std::nullopt;
    }
    return out;
}

std::string staging_name(std::string_view stem,
                         std::uint32_t pid,
                         std::uint32_t nanos,
                         std::uint32_t seq) {
    char seq_buf[16];
    std::snprintf(seq_buf, sizeof(seq_buf), "%08u", seq);
    return "." + std::string(stem) + ".tmp." + std::to_string(pid) + "." +
           std::to_string(nanos) + "." + seq_buf;
}

bool is_stale_staging_name(std::string_view name, std::uint32_t this_pid) {
    if (name.empty() || name[0] != '.') {
        return false;
    }
    const std::string_view rest = name.substr(1);
    const std::size_t tmp_pos = rest.find(".tmp.");
    if (tmp_pos == std::string_view::npos) {
        return false;
    }
    const std::string_view stem = rest.substr(0, tmp_pos);
    if (stem.empty()) {
        return false;
    }
    const std::string_view tail = rest.substr(tmp_pos + 5);

    std::size_t p1 = tail.find('.');
    if (p1 == std::string_view::npos) return false;
    std::size_t p2 = tail.find('.', p1 + 1);
    if (p2 == std::string_view::npos) return false;
    if (tail.find('.', p2 + 1) != std::string_view::npos) return false;

    const std::string_view pid_s = tail.substr(0, p1);
    const std::string_view nanos_s = tail.substr(p1 + 1, p2 - p1 - 1);
    const std::string_view seq_s = tail.substr(p2 + 1);

    if (seq_s.size() != 8) return false;

    std::uint32_t pid = 0, nanos = 0, seq = 0;
    if (!parse_u32_strict(seq_s, seq)) return false;
    if (!parse_u32_strict(nanos_s, nanos)) return false;
    if (!parse_u32_strict(pid_s, pid)) return false;
    return pid != this_pid;
}

// ---------------------------------------------------------------------------
// CommitError, CommitLock, size ceiling, ending guard
// ---------------------------------------------------------------------------

std::string CommitError::message() const {
    switch (kind) {
        case CommitErrorKind::Io:
            return "session commit: I/O error for " + path.string() + ": " + detail;
        case CommitErrorKind::Serialize:
            return "session commit: serialization failed: " + detail;
        case CommitErrorKind::Locked:
            return "session commit: another commit is already in flight";
        case CommitErrorKind::Write:
            return "session commit: write of member " + path.string() + " failed: " + detail;
    }
    return "session commit: unknown error";
}

CommitLock::Guard::~Guard() {
    if (lock_) {
        std::lock_guard<std::mutex> lk(lock_->mu_);
        lock_->in_flight_ = false;
        if (lock_->dirty_) {
            async::log_debug(
                "session::commit",
                "session commit lock released with a pending (dirty) commit request");
        }
    }
}

CommitLock::Guard& CommitLock::Guard::operator=(Guard&& o) noexcept {
    if (this != &o) {
        if (lock_) {
            std::lock_guard<std::mutex> lk(lock_->mu_);
            lock_->in_flight_ = false;
            if (lock_->dirty_) {
                async::log_debug(
                    "session::commit",
                    "session commit lock released with a pending (dirty) commit request");
            }
        }
        lock_ = std::exchange(o.lock_, nullptr);
    }
    return *this;
}

std::optional<CommitLock::Guard> CommitLock::try_guard() {
    std::lock_guard<std::mutex> lk(mu_);
    if (in_flight_) {
        dirty_ = true;
        return std::nullopt;
    }
    in_flight_ = true;
    return Guard(this);
}

bool CommitLock::mark_dirty() {
    std::lock_guard<std::mutex> lk(mu_);
    const bool prev = dirty_;
    dirty_ = true;
    return prev;
}

bool CommitLock::take_dirty() {
    std::lock_guard<std::mutex> lk(mu_);
    const bool prev = dirty_;
    dirty_ = false;
    return prev;
}

bool CommitLock::in_flight() const {
    std::lock_guard<std::mutex> lk(mu_);
    return in_flight_;
}

bool size_ceiling_hit(std::uint64_t total_bytes, const CommitPolicy& policy) {
    if (total_bytes <= policy.max_bundle_bytes) {
        return false;
    }
    if (SIZE_CEILING_WARNED.exchange(true, std::memory_order_seq_cst)) {
        return false;
    }
    async::log_warn(
        "session::commit",
        "session bundle exceeded session_max_bundle_bytes (" + std::to_string(total_bytes) +
            " > " + std::to_string(policy.max_bundle_bytes) +
            "); committing anyway (truncating history is worse than a large bundle)");
    return true;
}

ProcessEnding writable_ending(const ProcessEnding& ending) {
    if (ending.kind == ProcessEndingKind::HardKillInferred) {
        async::log_error(
            "session::commit",
            "session commit: ProcessEnding::HardKillInferred is loader-only; committing "
            "InProgress instead so the bundle never claims an unobserved death");
        return ProcessEnding::in_progress();
    }
    return ending;
}

// ---------------------------------------------------------------------------
// write_bundle & rewrite_manifest_ending
// ---------------------------------------------------------------------------

WriteBundleResult write_bundle(const std::filesystem::path& bundle,
                               std::string_view session_id,
                               const CapturePayload& payload,
                               ProcessEnding ending,
                               const CommitPolicy& policy,
                               CommitLock& lock) {
    const auto started = std::chrono::steady_clock::now();
    auto guard = lock.try_guard();
    if (!guard.has_value()) {
        return WriteBundleResult{
            std::nullopt,
            CommitError{CommitErrorKind::Locked, bundle, "another commit is already in flight"},
        };
    }

    const ProcessEnding safe_ending = writable_ending(ending);

    // C1: payloads, serialized once each into owned buffers.
    CommitError assemble_err;
    auto members_opt = assemble_members(session_id, payload, &assemble_err);
    if (!members_opt.has_value()) {
        return WriteBundleResult{std::nullopt, std::move(assemble_err)};
    }
    const auto& members = *members_opt;

    std::uint64_t total_bytes = 0;
    for (const auto& m : members) {
        total_bytes += m.byte_len;
    }
    (void)size_ceiling_hit(total_bytes, policy);

    // C2: diff against the last committed bytes.
    const MemberCacheMap cached = previous_members(bundle, session_id);

    // C3: write the changed members in normative order (already sorted).
    std::vector<std::string> members_written;
    std::size_t members_skipped_identical = 0;
    MemberCacheMap committed;
    for (const auto& member : members) {
        const std::filesystem::path path = bundle / member.rel_path;
        bool identical = false;
        if (auto it = cached.find(member.rel_path); it != cached.end()) {
            const auto& [cached_len, cached_fp, cached_bytes] = it->second;
            identical = (cached_len == member.byte_len && cached_fp == member.fingerprint &&
                         cached_bytes == member.bytes);
        }
        if (identical) {
            ++members_skipped_identical;
        } else {
            if (auto dir_err = ensure_parent_dir(path)) {
                return WriteBundleResult{std::nullopt, std::move(*dir_err)};
            }
            std::string write_err;
            if (!harness::fs::write_file_atomic(path, member.bytes, &write_err)) {
                return WriteBundleResult{
                    std::nullopt,
                    CommitError{CommitErrorKind::Write, path,
                                write_err.empty() ? "atomic write failed" : write_err},
                };
            }
            members_written.push_back(member.rel_path);
        }
        committed.emplace(member.rel_path,
                          std::make_tuple(member.byte_len, member.fingerprint, member.bytes));
    }

    // C4: the manifest, LAST. Nothing is written after it.
    Manifest manifest;
    manifest.format_version = FORMAT_VERSION;
    manifest.schema_version = SCHEMA_VERSION;
    manifest.session_id = std::string(session_id);
    manifest.committed_wall = format_local_rfc3339(std::chrono::system_clock::now());
    manifest.anchor_wall = anchor_wall();
    manifest.ending = safe_ending;
    manifest.identity_floors = payload.identity_floors;
    manifest.members.reserve(members.size());
    for (const auto& member : members) {
        manifest.members.push_back(ManifestMember{
            member.kind,
            member.rel_path,
            member.byte_len,
            member.fingerprint,
            member.saved.wall,
            member.saved.elapsed_secs,
        });
    }

    std::string manifest_ser_err;
    auto manifest_bytes = serialize_pretty(to_json(manifest), &manifest_ser_err);
    if (!manifest_bytes.has_value()) {
        return WriteBundleResult{
            std::nullopt,
            CommitError{CommitErrorKind::Serialize, {},
                        "serializing bundle member failed: " + manifest_ser_err},
        };
    }

    const std::filesystem::path mpath = manifest_path(bundle);
    if (auto dir_err = ensure_parent_dir(mpath)) {
        return WriteBundleResult{std::nullopt, std::move(*dir_err)};
    }
    {
        std::string write_err;
        if (!harness::fs::write_file_atomic(mpath, *manifest_bytes, &write_err)) {
            return WriteBundleResult{
                std::nullopt,
                CommitError{CommitErrorKind::Write, mpath,
                            write_err.empty() ? "atomic write failed" : write_err},
            };
        }
    }

    // C5: post-commit cleanup, best effort, never load-bearing.
    const std::size_t orphans_removed = sweep_orphans(bundle, manifest);

    // Publish the diff cache only after the commit point.
    {
        std::lock_guard<std::mutex> lk(last_commit_mutex());
        LastCommit last;
        last.bundle = bundle;
        last.session_id = std::string(session_id);
        last.manifest = manifest;
        last.members = std::move(committed);
        last_commit_storage() = std::move(last);
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);

    CommitReport report;
    report.members_written = std::move(members_written);
    report.members_skipped_identical = members_skipped_identical;
    report.manifest_bytes = static_cast<std::uint64_t>(manifest_bytes->size());
    report.orphans_removed = orphans_removed;
    report.duration = elapsed;
    return WriteBundleResult{std::move(report), std::nullopt};
}

WriteBundleResult rewrite_manifest_ending(const std::filesystem::path& bundle,
                                          ProcessEnding ending,
                                          CommitLock& lock) {
    const auto started = std::chrono::steady_clock::now();
    auto guard = lock.try_guard();
    if (!guard.has_value()) {
        return WriteBundleResult{
            std::nullopt,
            CommitError{CommitErrorKind::Locked, bundle, "another commit is already in flight"},
        };
    }

    const ProcessEnding safe_ending = writable_ending(ending);

    Manifest updated;
    {
        std::lock_guard<std::mutex> lk(last_commit_mutex());
        const auto& slot = last_commit_storage();
        if (!slot.has_value()) {
            return WriteBundleResult{
                std::nullopt,
                CommitError{CommitErrorKind::Io, bundle,
                            "no successful commit exists for this bundle yet"},
            };
        }
        if (slot->bundle != bundle) {
            return WriteBundleResult{
                std::nullopt,
                CommitError{CommitErrorKind::Io, bundle,
                            "the last successful commit was for a different bundle"},
            };
        }
        updated = slot->manifest;
    }

    updated.committed_wall = format_local_rfc3339(std::chrono::system_clock::now());
    updated.ending = safe_ending;

    std::string manifest_ser_err;
    auto manifest_bytes = serialize_pretty(to_json(updated), &manifest_ser_err);
    if (!manifest_bytes.has_value()) {
        return WriteBundleResult{
            std::nullopt,
            CommitError{CommitErrorKind::Serialize, {},
                        "serializing bundle member failed: " + manifest_ser_err},
        };
    }

    const std::filesystem::path mpath = manifest_path(bundle);
    if (auto dir_err = ensure_parent_dir(mpath)) {
        return WriteBundleResult{std::nullopt, std::move(*dir_err)};
    }
    {
        std::string write_err;
        if (!harness::fs::write_file_atomic(mpath, *manifest_bytes, &write_err)) {
            return WriteBundleResult{
                std::nullopt,
                CommitError{CommitErrorKind::Write, mpath,
                            write_err.empty() ? "atomic write failed" : write_err},
            };
        }
    }

    {
        std::lock_guard<std::mutex> lk(last_commit_mutex());
        if (auto& slot = last_commit_storage(); slot.has_value() && slot->bundle == bundle) {
            slot->manifest = updated;
        }
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);

    CommitReport report;
    report.members_written.push_back(std::string(MANIFEST_FILE));
    report.members_skipped_identical = 0;
    report.manifest_bytes = static_cast<std::uint64_t>(manifest_bytes->size());
    report.orphans_removed = 0;
    report.duration = elapsed;
    return WriteBundleResult{std::move(report), std::nullopt};
}

// ---------------------------------------------------------------------------
// Cache accessors
// ---------------------------------------------------------------------------

std::optional<Manifest> last_manifest(const std::filesystem::path& bundle) {
    std::lock_guard<std::mutex> lk(last_commit_mutex());
    const auto& slot = last_commit_storage();
    if (slot.has_value() && slot->bundle == bundle) {
        return slot->manifest;
    }
    return std::nullopt;
}

std::optional<LastCommit> last_commit_snapshot() {
    std::lock_guard<std::mutex> lk(last_commit_mutex());
    return last_commit_storage();
}

void reset_commit_cache_for_test() {
    std::lock_guard<std::mutex> lk(last_commit_mutex());
    last_commit_storage().reset();
    SIZE_CEILING_WARNED.store(false, std::memory_order_seq_cst);
}

} // namespace marmel::session

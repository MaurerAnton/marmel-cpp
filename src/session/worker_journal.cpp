// SPDX-License-Identifier: AGPL-3.0-only
// Per-worker history mirror and worker restore/installer seam.
// Rust origin: src/session/worker_journal.rs.

#include "marmel/session/session.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/types.hpp"

namespace marmel::session {

namespace {

std::atomic<std::uint64_t> CLOSED_SEQ{0};

std::shared_mutex& registry_mutex() {
    static std::shared_mutex mu;
    return mu;
}

std::map<std::string, std::shared_ptr<WorkerJournal>>& registry_storage() {
    static std::map<std::string, std::shared_ptr<WorkerJournal>> reg;
    return reg;
}

thread_local std::shared_ptr<WorkerJournal> tl_current_journal;

std::pair<std::vector<MessageRecord>, std::size_t> clamp_to_cap(
    std::vector<MessageRecord> records, std::size_t cap) {
    const std::size_t effective_cap = cap > 0 ? cap : 1;
    if (records.size() <= effective_cap) {
        return {std::move(records), 0};
    }
    const std::size_t dropped = records.size() - effective_cap;
    records.resize(effective_cap);
    return {std::move(records), dropped};
}

std::size_t prune_closed_journals() {
    // Never take a journal lock while holding the registry lock: is_closed()
    // and closed_seq_of() read atomics directly.
    std::unique_lock<std::shared_mutex> lock(registry_mutex());
    auto& reg = registry_storage();
    std::vector<std::pair<std::uint64_t, std::string>> closed;
    closed.reserve(reg.size());
    for (const auto& [key, journal] : reg) {
        if (journal && journal->is_closed()) {
            closed.emplace_back(journal->closed_seq_of(), key);
        }
    }
    if (closed.size() <= MAX_CLOSED_JOURNALS) {
        return 0;
    }
    std::sort(closed.begin(), closed.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    const std::size_t to_drop = closed.size() - MAX_CLOSED_JOURNALS;
    std::size_t dropped = 0;
    for (std::size_t i = 0; i < to_drop; ++i) {
        if (reg.erase(closed[i].second) > 0) {
            ++dropped;
        }
    }
    return dropped;
}

std::string history_source_debug(HistorySource source) {
    switch (source) {
        case HistorySource::LiveMirror:
            return "LiveMirror";
        case HistorySource::SeedOnly:
            return "SeedOnly";
        case HistorySource::NotCaptured:
            return "NotCaptured";
    }
    return "NotCaptured";
}

std::string worker_status_debug(WorkerStatus status) {
    switch (status) {
        case WorkerStatus::InProgress:
            return "InProgress";
        case WorkerStatus::Completed:
            return "Completed";
        case WorkerStatus::Failed:
            return "Failed";
        case WorkerStatus::Aborted:
            return "Aborted";
        case WorkerStatus::Unknown:
            return "Unknown";
        case WorkerStatus::Unrecoverable:
            return "Unrecoverable";
    }
    return "Unknown";
}

std::string non_restorable_kind_debug(NonRestorableKind kind) {
    switch (kind) {
        case NonRestorableKind::CancellationToken:
            return "CancellationToken";
        case NonRestorableKind::JoinHandle:
            return "JoinHandle";
        case NonRestorableKind::PtyProcess:
            return "PtyProcess";
        case NonRestorableKind::DropGuard:
            return "DropGuard";
        case NonRestorableKind::PendingNotice:
            return "PendingNotice";
        case NonRestorableKind::HarnessStats:
            return "HarnessStats";
        case NonRestorableKind::ToolSchemaCharge:
            return "ToolSchemaCharge";
        case NonRestorableKind::WorkerHistory:
            return "WorkerHistory";
        case NonRestorableKind::Other:
            return "Other";
    }
    return "Other";
}

std::string process_ending_debug(const ProcessEnding& ending) {
    switch (ending.kind) {
        case ProcessEndingKind::InProgress:
            return "InProgress";
        case ProcessEndingKind::CleanTail:
            return "CleanTail";
        case ProcessEndingKind::UserAbort:
            return "UserAbort";
        case ProcessEndingKind::Reset:
            return "Reset";
        case ProcessEndingKind::PlanArchived:
            return "PlanArchived";
        case ProcessEndingKind::PanicHook:
            return "PanicHook";
        case ProcessEndingKind::Signal:
            return "Signal(\"" + ending.signal_name + "\")";
        case ProcessEndingKind::HardKillInferred:
            return "HardKillInferred";
    }
    return "InProgress";
}

std::string trim_lower_ascii(std::string_view s) {
    std::size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    std::size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    std::string out;
    out.reserve(end - start);
    for (std::size_t i = start; i < end; ++i) {
        const unsigned char ch = static_cast<unsigned char>(s[i]);
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

bool starts_with(std::string_view s, std::string_view prefix) noexcept {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

void push_notice_unique(std::vector<NonRestorableNotice>& notices,
                        const NonRestorableNotice& notice) {
    for (const auto& existing : notices) {
        if (existing.kind == notice.kind && existing.subject == notice.subject) {
            return;
        }
    }
    notices.push_back(notice);
}

std::uint64_t wall_to_epoch_ms(const std::string& wall) {
    if (auto tp = parse_rfc3339(wall)) {
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(tp->time_since_epoch()).count();
        if (ms > 0) {
            return static_cast<std::uint64_t>(ms);
        }
    }
    const auto now_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    return now_ms > 0 ? static_cast<std::uint64_t>(now_ms) : 0;
}

std::vector<std::string> dispatched_calls(const WorkerSection& section) {
    std::vector<std::string> out;
    if (section.dangling.kind != DanglingStateKind::Dangling) {
        return out;
    }
    for (const auto& call : section.dangling.calls) {
        if (call.dispatched) {
            out.push_back(call.function_name + " (" + call.tool_call_id + ")");
        }
    }
    return out;
}

orchestrator::WorkerEntry restored_worker_entry(const WorkerSection& section) {
    orchestrator::WorkerEntry entry;
    entry.key = section.worker_key;
    entry.info.task_id = section.task_id;
    entry.info.agent_name = std::string(agents::agent_as_str(section.role));
    entry.info.prompt = section.brief;
    entry.info.started_at = section.started.to_instant();
    entry.info.started_wall_ms = wall_to_epoch_ms(section.started.wall);
    entry.info.context_tokens = section.context_tokens;
    entry.info.implementation_turns = section.counters.implementation_turns;
    entry.info.validation_rounds = section.counters.validation_rounds;
    entry.info.latest_validator_feedback = section.counters.latest_validator_feedback;
    entry.info.status = section.status_label;
    entry.info.cancel_token = orchestrator::global_cancellation_token().child_token();
    entry.last_tokens = section.last_tokens;
    entry.completed_seq = section.completed_seq;
    entry.is_active = !section.completed_seq.has_value();
    if (section.completed.has_value()) {
        entry.completed_at = section.completed->to_instant();
        entry.completed_wall_ms = wall_to_epoch_ms(section.completed->wall);
    } else {
        entry.completed_at = std::nullopt;
        entry.completed_wall_ms = std::nullopt;
    }
    entry.worker_id_seq_value = section.worker_id_seq_value;
    entry.queue_position = std::nullopt;
    entry.paused = false;
    return entry;
}

enum class InstallOutcome {
    Interrupted,
    Terminal,
    Unrecoverable,
    Rejected,
};

InstallOutcome install_one_worker(const WorkerSection& section, WorkerRestoreReport& report) {
    const std::string& key = section.worker_key;

    // Refuse to clobber an active live entry (the loader never overwrites a
    // running worker's cancellation token).
    if (auto existing = orchestrator::get_worker_entry(key);
        existing.has_value() && existing->is_active) {
        report.warnings.push_back(
            "restored worker '" + key +
            "' was not installed: a live entry already owns that key, and overwriting it "
            "would drop that worker's cancellation token");
        push_notice_unique(report.notices,
                           NonRestorableNotice{
                               NonRestorableKind::Other,
                               key,
                               "the restored record for " + key +
                                   " could not be installed because a live worker owns that key; "
                                   "the persisted history stays in the bundle and was not merged",
                           });
        return InstallOutcome::Rejected;
    }

    orchestrator::insert_restored_worker(restored_worker_entry(section));

    const std::vector<std::string> dispatched = dispatched_calls(section);
    if (!dispatched.empty()) {
        std::string joined;
        for (std::size_t i = 0; i < dispatched.size(); ++i) {
            if (i > 0) {
                joined += ", ";
            }
            joined += dispatched[i];
        }
        push_notice_unique(
            report.notices,
            NonRestorableNotice{
                NonRestorableKind::PtyProcess,
                key,
                key + " had " + std::to_string(dispatched.size()) + " dispatched tool call(s) (" +
                    joined +
                    ") whose PTY may have survived the kill and may still be mutating the "
                    "workspace — re-applying them is a double-apply",
            });
    }

    switch (section.status) {
        case WorkerStatus::InProgress:
        case WorkerStatus::Unknown: {
            if (starts_with(section.status_label, "Aborted")) {
                (void)orchestrator::retire_restored_worker(key);
                push_notice_unique(
                    report.notices,
                    NonRestorableNotice{
                        NonRestorableKind::Other,
                        key,
                        "worker " + key + " had been intentionally aborted; it is closed and retired",
                    });
                return InstallOutcome::Terminal;
            }

            (void)orchestrator::update_active_worker_status(key, INTERRUPTED_STATUS_LABEL);
            push_notice_unique(
                report.notices,
                NonRestorableNotice{
                    NonRestorableKind::CancellationToken,
                    key,
                    "the cancellation token of " + key +
                        " did not survive; a fresh token was attached, so cancelling this entry "
                        "cancels the placeholder, not the old task",
                });
            push_notice_unique(
                report.notices,
                NonRestorableNotice{
                    NonRestorableKind::JoinHandle,
                    key,
                    "no task exists for " + key +
                        ": its execution ended with the previous process and no result will ever "
                        "arrive for its pending calls",
                });
            push_notice_unique(
                report.notices,
                NonRestorableNotice{
                    NonRestorableKind::DropGuard,
                    key,
                    key +
                        " has no completion guard; closing its record goes through "
                        "retire_interrupted_worker, which draws COMPLETED_SEQ through the existing "
                        "path",
                });
            if (section.status == WorkerStatus::Unknown) {
                report.warnings.push_back(
                    "restored worker '" + key + "' has the unrecognized status label '" +
                    section.status_label +
                    "' (kept verbatim); it is treated as an open delegation");
            }
            if (section.history_source != HistorySource::LiveMirror) {
                push_notice_unique(
                    report.notices,
                    NonRestorableNotice{
                        NonRestorableKind::WorkerHistory,
                        key,
                        "the history of " + key + " is " +
                            history_source_debug(section.history_source) +
                            ", not a live mirror: what was persisted is the seed, and no full "
                            "transcript can be claimed for it",
                    });
            }
            report.interrupted.emplace_back(key, section.status_label);
            return section.status == WorkerStatus::InProgress ? InstallOutcome::Interrupted
                                                              : InstallOutcome::Terminal;
        }
        case WorkerStatus::Unrecoverable: {
            if (!section.completed_seq.has_value()) {
                (void)orchestrator::retire_restored_worker(key);
                report.warnings.push_back(
                    "unrecoverable worker '" + key +
                    "' carried no completed_seq; it was closed through the existing completion "
                    "path so it cannot be mistaken for an active worker");
            }
            const std::string reason_suffix =
                section.unrecoverable_reason.has_value()
                    ? " (" + *section.unrecoverable_reason + ")"
                    : "";
            push_notice_unique(
                report.notices,
                NonRestorableNotice{
                    NonRestorableKind::Other,
                    key,
                    "the worker file for " + key + " failed verification" + reason_suffix +
                        ": its name and task are kept, its history is gone",
                });
            push_notice_unique(
                report.notices,
                NonRestorableNotice{
                    NonRestorableKind::WorkerHistory,
                    key,
                    key + " is Unrecoverable: no message history was restorable",
                });
            report.unrecoverable.push_back(key);
            return InstallOutcome::Unrecoverable;
        }
        case WorkerStatus::Completed:
        case WorkerStatus::Failed:
        case WorkerStatus::Aborted: {
            if (!section.completed_seq.has_value()) {
                (void)orchestrator::retire_restored_worker(key);
                report.warnings.push_back(
                    "restored worker '" + key + "' had status " +
                    worker_status_debug(section.status) +
                    " but no completed_seq; it was closed through the existing completion path");
            }
            report.completed_restored.push_back(key);
            return InstallOutcome::Terminal;
        }
    }
    return InstallOutcome::Terminal;
}

std::string pad_right(std::string_view s, std::size_t width) {
    std::string out(s);
    if (out.size() < width) {
        out.append(width - out.size(), ' ');
    }
    return out;
}

std::vector<std::string> lost_kinds_for(std::string_view key,
                                        const WorkerRestoreReport& report) {
    std::vector<std::string> kinds;
    for (const auto& notice : report.notices) {
        if (notice.subject == key) {
            kinds.push_back(non_restorable_kind_debug(notice.kind));
        }
    }
    std::sort(kinds.begin(), kinds.end());
    kinds.erase(std::unique(kinds.begin(), kinds.end()), kinds.end());
    return kinds;
}

} // namespace

// ---------------------------------------------------------------------------
// WorkerSeed
// ---------------------------------------------------------------------------

WorkerSeed WorkerSeed::from_context(const agents::IsolatedContext& ctx) {
    WorkerSeed seed;
    seed.brief = ctx.brief;
    seed.snippets = ctx.snippets;
    seed.image_urls = ctx.image_urls;
    seed.audio_urls = ctx.audio_urls;
    seed.recursion_granted = false;
    return seed;
}

// ---------------------------------------------------------------------------
// WorkerJournal
// ---------------------------------------------------------------------------

WorkerJournal::WorkerJournal(std::string worker_key,
                             std::uint64_t worker_id_seq_value,
                             std::size_t mirror_cap)
    : worker_key_(std::move(worker_key)),
      worker_id_seq_value_(worker_id_seq_value),
      mirror_cap_(mirror_cap > 0 ? mirror_cap : 1) {}

void WorkerJournal::record_seed(const manager::ContextEngine& engine, const WorkerSeed& seed) {
    std::vector<MessageRecord> records;
    records.reserve(engine.messages().size());
    for (const auto& msg : engine.messages()) {
        records.push_back(MessageRecord::from_wire(msg));
    }
    auto [kept, dropped] = clamp_to_cap(std::move(records), mirror_cap_);
    std::lock_guard<std::mutex> lock(mu_);
    state_.records = std::move(kept);
    if (dropped > 0) {
        state_.truncated = true;
        state_.dropped += dropped;
    }
    state_.seeded = true;
    state_.seed = seed;
}

void WorkerJournal::mirrored_append(const types::Message& msg) {
    MessageRecord record = MessageRecord::from_wire(msg);
    std::lock_guard<std::mutex> lock(mu_);
    ++state_.live_mutations;
    const std::size_t cap = mirror_cap_ > 0 ? mirror_cap_ : 1;
    if (state_.records.size() >= cap) {
        state_.truncated = true;
        ++state_.dropped;
        return;
    }
    state_.records.push_back(std::move(record));
}

void WorkerJournal::mirrored_replace_last(const types::Message& msg) {
    MessageRecord record = MessageRecord::from_wire(msg);
    std::lock_guard<std::mutex> lock(mu_);
    ++state_.live_mutations;
    if (!state_.records.empty()) {
        state_.records.back() = std::move(record);
        return;
    }
    const std::size_t cap = mirror_cap_ > 0 ? mirror_cap_ : 1;
    if (state_.records.size() < cap) {
        state_.records.push_back(std::move(record));
    } else {
        state_.truncated = true;
        ++state_.dropped;
    }
}

void WorkerJournal::mirrored_collapse(const std::vector<types::Message>& messages) {
    std::vector<MessageRecord> records;
    records.reserve(messages.size());
    for (const auto& msg : messages) {
        records.push_back(MessageRecord::from_wire(msg));
    }
    auto [kept, dropped] = clamp_to_cap(std::move(records), mirror_cap_);
    std::lock_guard<std::mutex> lock(mu_);
    ++state_.live_mutations;
    state_.records = std::move(kept);
    if (dropped > 0) {
        state_.truncated = true;
        state_.dropped += dropped;
    }
}

std::vector<MessageRecord> WorkerJournal::snapshot() const {
    std::lock_guard<std::mutex> lock(mu_);
    return state_.records;
}

std::size_t WorkerJournal::len() const {
    std::lock_guard<std::mutex> lock(mu_);
    return state_.records.size();
}

bool WorkerJournal::is_empty() const {
    std::lock_guard<std::mutex> lock(mu_);
    return state_.records.empty();
}

HistorySource WorkerJournal::history_source() const {
    std::lock_guard<std::mutex> lock(mu_);
    if (state_.live_mutations > 0) {
        return HistorySource::LiveMirror;
    }
    if (state_.seeded) {
        return HistorySource::SeedOnly;
    }
    return HistorySource::NotCaptured;
}

bool WorkerJournal::was_truncated() const {
    std::lock_guard<std::mutex> lock(mu_);
    return state_.truncated;
}

std::size_t WorkerJournal::dropped_records() const {
    std::lock_guard<std::mutex> lock(mu_);
    return state_.dropped;
}

std::optional<WorkerSeed> WorkerJournal::seed() const {
    std::lock_guard<std::mutex> lock(mu_);
    return state_.seed;
}

std::tuple<std::vector<MessageRecord>, HistorySource, DanglingToolCallState>
WorkerJournal::project_history() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<MessageRecord> history = state_.records;
    HistorySource source = HistorySource::NotCaptured;
    if (state_.live_mutations > 0) {
        source = HistorySource::LiveMirror;
    } else if (state_.seeded) {
        source = HistorySource::SeedOnly;
    }
    DanglingToolCallState dangling = DanglingToolCallState::observe(history);
    return {std::move(history), source, std::move(dangling)};
}

std::optional<NonRestorableNotice> WorkerJournal::truncation_notice() const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!state_.truncated) {
        return std::nullopt;
    }
    const std::size_t cap = mirror_cap_ > 0 ? mirror_cap_ : 1;
    return NonRestorableNotice{
        NonRestorableKind::WorkerHistory,
        worker_key_,
        "the mirror for " + worker_key_ + " held at most " + std::to_string(cap) +
            " records and refused " + std::to_string(state_.dropped) +
            " of them: the persisted history is truncated, not complete",
    };
}

std::size_t WorkerJournal::close() {
    if (closed_.exchange(true, std::memory_order_seq_cst)) {
        return 0;
    }
    const std::uint64_t seq = CLOSED_SEQ.fetch_add(1, std::memory_order_seq_cst);
    closed_seq_.store(seq, std::memory_order_seq_cst);
    return prune_closed_journals();
}

// ---------------------------------------------------------------------------
// Scoped handle + process-wide registry
// ---------------------------------------------------------------------------

ScopedWorkerJournal::ScopedWorkerJournal(std::shared_ptr<WorkerJournal> journal) {
    prev_ = tl_current_journal;
    tl_current_journal = std::move(journal);
}

ScopedWorkerJournal::~ScopedWorkerJournal() {
    tl_current_journal = std::move(prev_);
}

std::shared_ptr<WorkerJournal> current_journal() {
    return tl_current_journal;
}

std::shared_ptr<WorkerJournal> open_worker_journal(std::string_view worker_key,
                                                   std::uint64_t worker_id_seq_value,
                                                   std::size_t mirror_cap) {
    auto journal = std::make_shared<WorkerJournal>(std::string(worker_key), worker_id_seq_value,
                                                   mirror_cap);
    {
        std::unique_lock<std::shared_mutex> lock(registry_mutex());
        std::string key(worker_key);
        auto it = registry_storage().find(key);
        const bool replaced = (it != registry_storage().end());
        if (replaced) {
            it->second = journal;
        } else {
            registry_storage().emplace(std::move(key), journal);
        }
        if (replaced) {
            async::log_warn(
                "session::worker_journal",
                "worker journal for '" + std::string(worker_key) +
                    "' was already registered; the new mirror replaces it (the old history is "
                    "no longer harvestable)");
        }
    }
    return journal;
}

std::shared_ptr<WorkerJournal> registry_get(std::string_view worker_key) {
    std::shared_lock<std::shared_mutex> lock(registry_mutex());
    const auto& reg = registry_storage();
    auto it = reg.find(std::string(worker_key));
    if (it == reg.end()) {
        return nullptr;
    }
    return it->second;
}

std::vector<std::shared_ptr<WorkerJournal>> registry_snapshot() {
    std::shared_lock<std::shared_mutex> lock(registry_mutex());
    std::vector<std::shared_ptr<WorkerJournal>> out;
    const auto& reg = registry_storage();
    out.reserve(reg.size());
    for (const auto& [_, journal] : reg) {
        out.push_back(journal);
    }
    return out;
}

std::vector<std::string> registry_keys() {
    std::shared_lock<std::shared_mutex> lock(registry_mutex());
    std::vector<std::string> out;
    const auto& reg = registry_storage();
    out.reserve(reg.size());
    for (const auto& [key, _] : reg) {
        out.push_back(key);
    }
    return out;
}

std::size_t registry_len() {
    std::shared_lock<std::shared_mutex> lock(registry_mutex());
    return registry_storage().size();
}

std::shared_ptr<WorkerJournal> unregister_worker_journal(std::string_view worker_key) {
    std::unique_lock<std::shared_mutex> lock(registry_mutex());
    auto& reg = registry_storage();
    auto it = reg.find(std::string(worker_key));
    if (it == reg.end()) {
        return nullptr;
    }
    auto old = std::move(it->second);
    reg.erase(it);
    return old;
}

void clear_worker_journal_registry_for_test() {
    std::unique_lock<std::shared_mutex> lock(registry_mutex());
    registry_storage().clear();
}

// ---------------------------------------------------------------------------
// Mirror glue
// ---------------------------------------------------------------------------

void mirror_append(manager::ContextEngine& engine,
                   WorkerJournal* journal,
                   types::Message msg) {
    if (journal) {
        journal->mirrored_append(msg);
    }
    engine.append(std::move(msg));
}

void mirror_replace_last(manager::ContextEngine& engine,
                         WorkerJournal* journal,
                         types::Message msg) {
    if (journal) {
        journal->mirrored_replace_last(msg);
    }
    engine.replace_last(std::move(msg));
}

void mirror_collapse(const manager::ContextEngine& engine, WorkerJournal* journal) {
    if (journal) {
        journal->mirrored_collapse(engine.messages());
    }
}

void mirror_append_here(manager::ContextEngine& engine, types::Message msg) {
    auto journal = current_journal();
    mirror_append(engine, journal.get(), std::move(msg));
}

void mirror_replace_last_here(manager::ContextEngine& engine, types::Message msg) {
    auto journal = current_journal();
    mirror_replace_last(engine, journal.get(), std::move(msg));
}

void mirror_collapse_here(const manager::ContextEngine& engine) {
    auto journal = current_journal();
    mirror_collapse(engine, journal.get());
}

// ---------------------------------------------------------------------------
// Capture-side projection
// ---------------------------------------------------------------------------

WorkerStatus project_status(const orchestrator::WorkerEntry& entry) {
    const std::string& label = entry.info.status;
    if (starts_with(label, "Aborted")) {
        return WorkerStatus::Aborted;
    }
    if (starts_with(label, "Failed")) {
        return WorkerStatus::Failed;
    }
    if (starts_with(label, "Interrupted") || label == INTERRUPTED_STATUS_LABEL) {
        return WorkerStatus::Aborted;
    }
    if (!entry.completed_seq.has_value()) {
        return WorkerStatus::InProgress;
    }
    if (label == "Completed" || label == "Approved" || label == "Approved (validated)") {
        return WorkerStatus::Completed;
    }
    return WorkerStatus::Unknown;
}

WorkerSection project_worker_section(const orchestrator::WorkerEntry& entry,
                                     const WorkerJournal* journal) {
    std::vector<MessageRecord> history;
    HistorySource history_source = HistorySource::NotCaptured;
    DanglingToolCallState dangling = DanglingToolCallState::balanced();
    if (journal) {
        std::tie(history, history_source, dangling) = journal->project_history();
    }

    std::optional<WorkerSeed> seed_opt;
    if (journal) {
        seed_opt = journal->seed();
    }
    const WorkerSeed seed = seed_opt.value_or(WorkerSeed{});
    const std::string brief = seed.brief.empty() ? entry.info.prompt : seed.brief;

    std::vector<NonRestorableNotice> non_restorable;
    if (journal) {
        if (auto notice = journal->truncation_notice()) {
            non_restorable.push_back(std::move(*notice));
        }
    }
    for (auto& n : pending_notice_notices(entry.key)) {
        non_restorable.push_back(std::move(n));
    }
    if (history_source != HistorySource::LiveMirror) {
        non_restorable.push_back(NonRestorableNotice{
            NonRestorableKind::WorkerHistory,
            entry.key,
            "history for " + entry.key + " is " + history_source_debug(history_source) +
                ": the mirrored transcript was never observed, so the persisted record carries "
                "the brief only",
        });
    }

    agents::Agent role = agents::agent_from_str(entry.info.agent_name).value_or(
        agents::Agent::Generalist);

    const auto started_wall_tp = std::chrono::system_clock::time_point(
        std::chrono::milliseconds(entry.info.started_wall_ms));

    std::optional<TimePoint> completed;
    if (entry.completed_at.has_value() && entry.completed_wall_ms.has_value()) {
        const auto completed_wall_tp = std::chrono::system_clock::time_point(
            std::chrono::milliseconds(*entry.completed_wall_ms));
        completed = TimePoint::from_instant_with_wall(*entry.completed_at, completed_wall_tp);
    }

    const double worked_secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - entry.info.started_at)
            .count();

    WorkerSection section;
    section.worker_key = entry.key;
    section.worker_id_seq_value = entry.worker_id_seq_value;
    section.role = role;
    section.task_id = entry.info.task_id;
    section.status = project_status(entry);
    section.status_label = entry.info.status;
    section.started = TimePoint::from_instant_with_wall(entry.info.started_at, started_wall_tp);
    section.completed = completed;
    section.last_activity = std::nullopt;
    section.worked_secs = worked_secs;
    section.completed_seq = entry.completed_seq;
    section.context_tokens = entry.info.context_tokens;
    section.last_tokens = entry.last_tokens;
    section.counters.implementation_turns = entry.info.implementation_turns;
    section.counters.validation_rounds = entry.info.validation_rounds;
    section.counters.latest_validator_feedback = entry.info.latest_validator_feedback;
    section.brief = brief;
    section.snippets = seed.snippets;
    section.image_urls = seed.image_urls;
    section.audio_urls = seed.audio_urls;
    section.recursion_granted = seed.recursion_granted;
    section.history = std::move(history);
    section.history_source = history_source;
    section.dangling = std::move(dangling);
    section.unrecoverable_reason = std::nullopt;
    section.non_restorable = std::move(non_restorable);
    return section;
}

// ---------------------------------------------------------------------------
// Restore installer
// ---------------------------------------------------------------------------

WorkerRestoreReport install_restored_workers(const std::vector<WorkerSection>& workers,
                                             const IdentityFloors& floors) {
    WorkerRestoreReport report;

    // Step 1 — floors first via fetch_max.
    const std::uint64_t previous_worker_ids = orchestrator::worker_id_floor();
    orchestrator::seed_worker_id_floor(floors.worker_id_seq_floor);
    const std::uint64_t previous_completed = orchestrator::completed_seq_floor();
    orchestrator::seed_completed_seq_floor(floors.completed_seq_floor);
    const std::uint64_t previous_notices =
        orchestrator::notice::seed_notice_id_floor(floors.notice_id_floor);

    if (previous_worker_ids > floors.worker_id_seq_floor) {
        report.warnings.push_back(
            "WORKER_ID_SEQ was already at " + std::to_string(previous_worker_ids) +
            ", above the bundle floor " + std::to_string(floors.worker_id_seq_floor) +
            " — this process issued ids the bundle never saw");
    }
    if (previous_completed > floors.completed_seq_floor) {
        report.warnings.push_back(
            "COMPLETED_SEQ was already at " + std::to_string(previous_completed) +
            ", above the bundle floor " + std::to_string(floors.completed_seq_floor));
    }
    if (previous_notices > floors.notice_id_floor) {
        report.warnings.push_back(
            "NEXT_NOTICE_ID was already at " + std::to_string(previous_notices) +
            ", above the bundle floor " + std::to_string(floors.notice_id_floor));
    }

    // Step 2 — insert under exact stored keys, sorted by key for deterministic report.
    std::vector<const WorkerSection*> sorted;
    sorted.reserve(workers.size());
    for (const auto& section : workers) {
        sorted.push_back(&section);
    }
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](const WorkerSection* a, const WorkerSection* b) {
                         return a->worker_key < b->worker_key;
                     });

    for (const WorkerSection* section : sorted) {
        (void)install_one_worker(*section, report);
    }

    // Step 3 — completed ring cap enforcement is handled by insert_restored_worker.
    report.completed_dropped_by_ring_cap = 0;
    return report;
}

std::optional<std::uint64_t> retire_interrupted_worker(std::string_view worker_key) {
    return orchestrator::retire_restored_worker(worker_key);
}

std::vector<NonRestorableNotice> pending_notice_notices(std::string_view worker_key) {
    std::vector<NonRestorableNotice> out;
    const std::string target = trim_lower_ascii(worker_key);
    const auto all = orchestrator::notice::all_pending_notices();
    for (const auto& notice : all) {
        if (trim_lower_ascii(notice.target_worker) == target) {
            out.push_back(NonRestorableNotice{
                NonRestorableKind::PendingNotice,
                std::string(worker_key),
                "steering notice " + notice.notice_id + " was queued for " +
                    std::string(worker_key) +
                    " at capture time and was never delivered: it lived in the memory of the "
                    "process that ended, and the notice id counter was preserved so the id is "
                    "not reused",
            });
        }
    }
    return out;
}

std::vector<NonRestorableNotice> queued_notice_notices(std::string_view worker_key,
                                                       std::size_t count) {
    const std::size_t total = count == 0 ? 1 : count;
    std::vector<NonRestorableNotice> out;
    out.reserve(total);
    for (std::size_t i = 0; i < total; ++i) {
        out.push_back(NonRestorableNotice{
            NonRestorableKind::PendingNotice,
            std::string(worker_key),
            "a steering notice queued for " + std::string(worker_key) +
                " in the previous process was never delivered and its queue did not survive the "
                "restart",
        });
    }
    return out;
}

std::string restore_notice(const WorkerRestoreReport& report, const ProcessEnding& ending) {
    const ProcessEnding derived = derive_ending(ending);
    std::string out;
    out.append(SESSION_RESTORE_NOTICE_PREFIX);
    out.append("). This process restarted from its session bundle (previous ending: ");
    out.append(process_ending_debug(derived));
    out.append(", stored ending: ");
    out.append(process_ending_debug(ending));
    out.append("). ");

    if (report.interrupted.empty()) {
        out.append("No specialist worker was in flight when the previous process stopped.");
        return out;
    }

    out.append(
        "The work below was in flight when the previous process stopped. Its history is "
        "restored; its execution is NOT running — no task exists to continue it and no result "
        "will ever arrive for its pending calls.");

    for (std::size_t i = 0; i < report.interrupted.size(); ++i) {
        const auto& [key, prior_label] = report.interrupted[i];
        out.append("\n\n  [");
        out.append(std::to_string(i + 1));
        out.append("] ");
        out.append(pad_right(key, 22));
        out.append(" status: ");
        out.append(prior_label);
        out.append(" -> ");
        out.append(INTERRUPTED_STATUS_LABEL);

        const auto lost = lost_kinds_for(key, report);
        if (!lost.empty()) {
            out.append("\n      lost: ");
            for (std::size_t j = 0; j < lost.size(); ++j) {
                if (j > 0) {
                    out.append(", ");
                }
                out.append(lost[j]);
            }
        }

        bool has_pty_risk = false;
        for (const auto& notice : report.notices) {
            if (notice.subject == key && notice.kind == NonRestorableKind::PtyProcess) {
                has_pty_risk = true;
                break;
            }
        }
        if (has_pty_risk) {
            out.append(
                "\n      -> do NOT assume the task is finished; do NOT re-run a dispatched "
                "command blindly");
        }
    }

    out.append("\n\n");
    bool any_side_effect_risk = false;
    for (const auto& notice : report.notices) {
        if (notice.kind == NonRestorableKind::PtyProcess) {
            any_side_effect_risk = true;
            break;
        }
    }
    if (!any_side_effect_risk) {
        out.append(
            "To continue an interrupted item, either delegate the task again from a fresh "
            "brief, or continue it from its restored history. Decide from the current workspace "
            "state, not from this notice.");
    } else {
        out.append(
            "Items whose tool call was dispatched cannot be continued safely — the call may "
            "already have applied changes. For those, retire the record or delegate again from "
            "a fresh brief. Decide from the current workspace state, not from this notice.");
    }
    return out;
}

types::Message restore_notice_message(const WorkerRestoreReport& report,
                                      const ProcessEnding& ending) {
    return types::Message::user(restore_notice(report, ending));
}

} // namespace marmel::session

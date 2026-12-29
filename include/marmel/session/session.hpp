// SPDX-License-Identifier: AGPL-3.0-only
// Durable session bundle format, time projection, atomic manifest-last commit,
// verify-before-parse restore ladder (L0-L9 + N0-N6), manager capture holder,
// and per-worker history journal mirror.
// Rust origin: src/session/{mod,format/*,time,manager_capture,worker_journal,commit,restore}.rs.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/agents/runner.hpp"
#include "marmel/json.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/types.hpp"

namespace marmel::session {

inline constexpr int EXIT_RESTORE_REFUSED = 3;
inline constexpr std::uint32_t FORMAT_VERSION = 1;
inline constexpr std::uint32_t SCHEMA_VERSION = 1;

inline constexpr std::string_view BUNDLE_DIR_NAME = "session";
inline constexpr std::string_view MANIFEST_FILE = "manifest.json";
inline constexpr std::string_view MANAGER_FILE = "manager.json";
inline constexpr std::string_view UI_FILE = "ui.json";
inline constexpr std::string_view WORKERS_DIR_NAME = "workers";
inline constexpr std::string_view LEGACY_TRANSCRIPT_FILE = ".session_transcript.json";
inline constexpr std::string_view LEGACY_UI_TRANSCRIPT_FILE = ".ui_transcript.json";

inline constexpr std::string_view ABORTED_TOOL_RESULT = "(aborted)";
static_assert(ABORTED_TOOL_RESULT == manager::ABORTED_TOOL_RESULT,
              "session::ABORTED_TOOL_RESULT must match manager::ABORTED_TOOL_RESULT");

inline constexpr std::string_view SESSION_RESTORE_NOTICE_PREFIX = "(SYSTEM: SESSION RESTORED";
inline constexpr std::string_view INTERRUPTED_STATUS_LABEL = "Interrupted by restart";
inline constexpr std::size_t MAX_CLOSED_JOURNALS = 10;

inline constexpr std::array<std::string_view, 4> FOCUSED_PANELS = {
    "chat", "input", "plan", "subagents",
};
inline constexpr std::array<std::string_view, 4> VIEW_MODES = {
    "transcript", "plan", "workers", "split",
};

/// FNV-1a 64-bit fingerprint over exact member bytes.
std::uint64_t fingerprint(std::string_view bytes) noexcept;
std::uint64_t fingerprint(const std::vector<std::uint8_t>& bytes) noexcept;

/// Single path authority: delegates to Plan::session_bundle_path().
std::filesystem::path bundle_dir(const manager::Plan& plan);

/// Wall clock formatted in RFC3339 with local offset (e.g. "2026-12-29T04:00:00+01:00").
std::string format_local_rfc3339(std::chrono::system_clock::time_point tp);
std::optional<std::chrono::system_clock::time_point> parse_rfc3339(std::string_view s);

// ---------------------------------------------------------------------------
// TimePoint & process monotonic anchor (session/time.rs)
// ---------------------------------------------------------------------------

struct TimePoint {
    double elapsed_secs = 0.0;
    std::string wall; // RFC3339 local timestamp

    bool is_sane() const noexcept;
    std::chrono::steady_clock::time_point to_instant() const;

    static TimePoint now();
    static TimePoint from_instant(std::chrono::steady_clock::time_point instant);
    static TimePoint from_instant_with_wall(std::chrono::steady_clock::time_point instant,
                                            std::chrono::system_clock::time_point wall_tp);

    bool operator==(const TimePoint& o) const = default;
};

std::pair<std::chrono::steady_clock::time_point, std::chrono::system_clock::time_point> time_anchor();
std::string anchor_wall();

// ---------------------------------------------------------------------------
// Loss-proof MessageRecord (session/format/messages.rs)
// ---------------------------------------------------------------------------

struct ToolFunctionRecord {
    std::string name;
    std::string arguments; // Opaque JSON string, persisted verbatim
    bool operator==(const ToolFunctionRecord& o) const = default;
};

struct ToolCallRecord {
    std::string id;
    std::string kind = "function";
    ToolFunctionRecord function;

    static ToolCallRecord from_wire(const types::ToolCall& tc);
    types::ToolCall into_wire() const;
    bool is_malformed() const;
    bool operator==(const ToolCallRecord& o) const = default;
};

enum class MessageRecordRole {
    System,
    User,
    Assistant,
    Tool,
};

struct MessageRecord {
    MessageRecordRole role = MessageRecordRole::User;
    /// For System/User/Tool: always engaged. For Assistant: nullopt vs Some("") is preserved!
    std::optional<std::string> content;
    std::optional<std::string> reasoning_content;
    std::vector<ToolCallRecord> tool_calls;
    std::string tool_call_id;

    static MessageRecord from_wire(const types::Message& msg);
    types::Message into_wire() const;
    std::string_view role_str() const noexcept;
    std::optional<std::string_view> content_view() const noexcept;
    bool operator==(const MessageRecord& o) const = default;
};

// ---------------------------------------------------------------------------
// Refusal & RepairReport & NonRestorableNotice (session/format/restore.rs)
// ---------------------------------------------------------------------------

enum class RefusalCode {
    FormatVersion,
    SchemaVersion,
    UnknownField,
    Json,
    MissingMember,
    ByteLen,
    Fingerprint,
    PinViolation,
    NormalizationUnstable,
    HeaderManifestDisagreement,
    Io,
};

std::string_view refusal_code_label(RefusalCode code) noexcept;

struct Refusal {
    RefusalCode code = RefusalCode::Json;
    std::string message;
    std::optional<std::string> member;

    static Refusal make(RefusalCode c, std::string msg, std::optional<std::string> mem = std::nullopt) {
        return {c, std::move(msg), std::move(mem)};
    }
    std::string display(const std::filesystem::path& bundle) const;
    bool operator==(const Refusal& o) const = default;
};

enum class NonRestorableKind {
    CancellationToken,
    JoinHandle,
    PtyProcess,
    DropGuard,
    PendingNotice,
    HarnessStats,
    ToolSchemaCharge,
    WorkerHistory,
    Other,
};

struct NonRestorableNotice {
    NonRestorableKind kind = NonRestorableKind::Other;
    std::string subject;
    std::string detail;
    bool operator==(const NonRestorableNotice& o) const = default;
};

bool is_actionable_restore_warning(std::string_view warning) noexcept;
bool is_actionable_restore_notice(const NonRestorableNotice& notice) noexcept;

struct WorkerRepairCounts {
    std::string key;
    std::size_t before = 0;
    std::size_t after = 0;
    std::vector<std::string> applied_rules;
    bool operator==(const WorkerRepairCounts& o) const = default;
};

struct RepairReport {
    bool pins_verified = false;
    std::optional<std::uint32_t> pinned_prefix_end_expected;
    std::optional<std::uint32_t> pinned_prefix_end_actual;
    std::size_t orphan_tool_results_pruned = 0;
    std::size_t aborted_results_synthesized = 0;
    std::size_t tool_results_regrouped = 0;
    std::uint8_t normalization_passes = 0;
    bool normalization_stable = false;
    std::size_t manager_messages_before = 0;
    std::size_t manager_messages_after = 0;
    std::size_t ui_lines_restored = 0;
    std::size_t workers_restored = 0;
    std::vector<std::string> workers_unrecoverable;
    std::size_t completed_dropped_by_ring_cap = 0;
    std::vector<NonRestorableNotice> notices;
    std::vector<std::string> warnings;
    std::vector<WorkerRepairCounts> worker_counts;
    bool operator==(const RepairReport& o) const = default;
};

struct AppliedRule {
    static constexpr std::string_view N1_PRUNE = "N1 prune orphan result";
    static constexpr std::string_view N2_SYNTHESIZE = "N2 synthesize aborted result";
    static constexpr std::string_view N2_REGROUP = "N2 regroup result";
    static constexpr std::string_view N2_DEDUPLICATE = "N2 drop duplicate result";

    std::string rule;
    std::string tool_call_id;
    std::optional<std::size_t> index_before;
    std::optional<std::size_t> index_after;
    bool operator==(const AppliedRule& o) const = default;
};

struct NormalizeReport {
    std::vector<std::string> pruned_orphan_ids;
    std::vector<std::string> synthesized_aborted_ids;
    std::vector<std::string> regrouped_ids;
    std::vector<std::string> dropped_duplicate_ids;
    std::vector<AppliedRule> applied;
    std::vector<std::string> n6_disagreements;
    std::uint8_t passes = 0;
    bool stable = false;
    std::size_t pinned_prefix_end_before = 0;
    std::size_t pinned_prefix_end_after = 0;
    std::size_t messages_before = 0;
    std::size_t messages_after = 0;
    bool operator==(const NormalizeReport& o) const = default;
};

enum class PinStage {
    Stored,
    Installed,
};

inline constexpr std::string_view pin_stage_label(PinStage s) noexcept {
    return s == PinStage::Stored ? "stored" : "installed";
}

// ---------------------------------------------------------------------------
// Envelope, Manager, Worker, UI Sections (session/format/{envelope,worker,ui}.rs)
// ---------------------------------------------------------------------------

enum class SectionKind {
    Manager,
    Ui,
    Worker,
};

enum class ProcessEndingKind {
    InProgress,
    CleanTail,
    UserAbort,
    Reset,
    PlanArchived,
    PanicHook,
    Signal,
    HardKillInferred,
};

struct ProcessEnding {
    ProcessEndingKind kind = ProcessEndingKind::InProgress;
    std::string signal_name; // Only for Signal

    static ProcessEnding in_progress() { return {ProcessEndingKind::InProgress, {}}; }
    static ProcessEnding clean_tail() { return {ProcessEndingKind::CleanTail, {}}; }
    static ProcessEnding user_abort() { return {ProcessEndingKind::UserAbort, {}}; }
    static ProcessEnding reset() { return {ProcessEndingKind::Reset, {}}; }
    static ProcessEnding plan_archived() { return {ProcessEndingKind::PlanArchived, {}}; }
    static ProcessEnding panic_hook() { return {ProcessEndingKind::PanicHook, {}}; }
    static ProcessEnding signal(std::string name) { return {ProcessEndingKind::Signal, std::move(name)}; }
    static ProcessEnding hard_kill_inferred() { return {ProcessEndingKind::HardKillInferred, {}}; }
    bool operator==(const ProcessEnding& o) const = default;
};

struct IdentityFloors {
    std::uint64_t worker_id_seq_floor = 0;
    std::uint64_t completed_seq_floor = 0;
    std::uint64_t notice_id_floor = 1;
    bool operator==(const IdentityFloors& o) const = default;
};

struct ManifestMember {
    SectionKind kind = SectionKind::Manager;
    std::string rel_path;
    std::uint64_t byte_len = 0;
    std::uint64_t fingerprint = 0;
    std::string saved_wall;
    double saved_elapsed_secs = 0.0;
    bool operator==(const ManifestMember& o) const = default;
};

struct Manifest {
    std::uint32_t format_version = FORMAT_VERSION;
    std::uint32_t schema_version = SCHEMA_VERSION;
    std::string session_id;
    std::string committed_wall;
    std::string anchor_wall;
    ProcessEnding ending = ProcessEnding::in_progress();
    IdentityFloors identity_floors;
    std::vector<ManifestMember> members;
    bool operator==(const Manifest& o) const = default;
};

struct SectionHeader {
    std::uint32_t format_version = FORMAT_VERSION;
    std::uint32_t schema_version = SCHEMA_VERSION;
    std::string session_id;
    SectionKind kind = SectionKind::Manager;
    std::string saved_wall;
    double saved_elapsed_secs = 0.0;
    std::uint32_t member_count = 1;
    std::uint32_t member_index = 0;
    bool operator==(const SectionHeader& o) const = default;
};

struct PinWitness {
    std::uint32_t system_prompt_len = 0;
    std::uint32_t goal_len = 0;
    bool operator==(const PinWitness& o) const = default;
};

std::optional<PinWitness> witness_of(const std::vector<MessageRecord>& messages);

struct DanglingCall {
    std::string tool_call_id;
    std::string function_name;
    std::string arguments;
    bool dispatched = false;
    bool operator==(const DanglingCall& o) const = default;
};

enum class DanglingStateKind {
    Balanced,
    Dangling,
    OrphanedResults,
    Healed,
};

struct DanglingToolCallState {
    DanglingStateKind kind = DanglingStateKind::Balanced;
    std::vector<DanglingCall> calls;
    std::vector<std::string> tool_call_ids;
    std::vector<std::string> aborted_tool_call_ids;

    static DanglingToolCallState balanced() { return {}; }
    static DanglingToolCallState observe(const std::vector<MessageRecord>& messages);
    bool operator==(const DanglingToolCallState& o) const = default;
};

struct ManagerSection {
    std::vector<MessageRecord> messages;
    std::uint32_t pinned_prefix_end = 0;
    PinWitness pin_witness;
    std::size_t max_context_tokens = 0;
    bool rebirth_advisory_emitted = false;
    std::size_t consecutive_rebirths = 0;
    DanglingToolCallState dangling;
    bool operator==(const ManagerSection& o) const = default;
};

struct ManagerFile {
    SectionHeader header;
    ManagerSection section;
    bool operator==(const ManagerFile& o) const = default;
};

enum class WorkerStatus {
    InProgress,
    Completed,
    Failed,
    Aborted,
    Unknown,
    Unrecoverable,
};

struct WorkerCounters {
    std::size_t implementation_turns = 0;
    std::size_t validation_rounds = 0;
    std::optional<std::string> latest_validator_feedback;
    bool operator==(const WorkerCounters& o) const = default;
};

enum class HistorySource {
    LiveMirror,
    SeedOnly,
    NotCaptured,
};

struct WorkerSection {
    std::string worker_key;
    std::uint64_t worker_id_seq_value = 0;
    agents::Agent role = agents::Agent::Coder;
    std::optional<std::string> task_id;
    WorkerStatus status = WorkerStatus::InProgress;
    std::string status_label;
    TimePoint started;
    std::optional<TimePoint> completed;
    std::optional<TimePoint> last_activity;
    double worked_secs = 0.0;
    std::optional<std::uint64_t> completed_seq;
    std::size_t context_tokens = 0;
    std::size_t last_tokens = 0;
    WorkerCounters counters;
    std::string brief;
    std::vector<std::string> snippets;
    std::vector<std::string> image_urls;
    std::vector<std::string> audio_urls;
    bool recursion_granted = false;
    std::vector<MessageRecord> history;
    HistorySource history_source = HistorySource::NotCaptured;
    DanglingToolCallState dangling;
    std::optional<std::string> unrecoverable_reason;
    std::vector<NonRestorableNotice> non_restorable;
    bool operator==(const WorkerSection& o) const = default;
};

struct WorkerFile {
    SectionHeader header;
    WorkerSection section;
    bool operator==(const WorkerFile& o) const = default;
};

std::vector<std::string> identity_floors_sanity_violations(
    const IdentityFloors& floors, const std::vector<WorkerSection>& workers);

struct QueuePanel {
    std::size_t position = 0;
    std::size_t of = 0;
    bool operator==(const QueuePanel& o) const = default;
};

struct SubagentPanel {
    std::string name;
    std::optional<std::string> task_id;
    std::string prompt;
    std::vector<std::string> logs;
    std::string thinking;
    std::string content;
    bool is_active = false;
    std::size_t context_tokens = 0;
    double worked_duration_secs = 0.0;
    std::optional<TimePoint> started_at;
    std::optional<TimePoint> last_activity_at;
    std::optional<std::string> turn_thinking;
    std::optional<bool> is_thinking;
    std::optional<QueuePanel> queue;
    bool paused = false;
    bool operator==(const SubagentPanel& o) const = default;
};

enum class UiJournalRecordKind {
    User,
    Assistant,
    SteerResponse,
    ToolCall,
    ToolResult,
    TaskCompleted,
    TaskFailed,
    Status,
};

struct UiJournalRecord {
    UiJournalRecordKind kind = UiJournalRecordKind::Status;
    std::string text;
    std::optional<std::string> content;
    std::optional<std::string> thinking;
    std::string display;
    std::string task_id;
    std::optional<std::string> reason;
    bool operator==(const UiJournalRecord& o) const = default;
};

struct ComposerState {
    std::string input_text;
    std::size_t cursor = 0;
    std::string input_draft;
    std::vector<std::string> history;
    std::optional<std::size_t> history_index;
    bool operator==(const ComposerState& o) const = default;
};

struct ViewState {
    std::uint16_t chat_scroll = 0;
    std::uint16_t plan_scroll = 0;
    std::uint16_t subagent_scroll = 0;
    std::uint16_t subagent_list_scroll = 0;
    std::size_t selected_subagent_idx = 0;
    std::string focused_panel = "chat";
    bool show_thought = false;
    bool show_subagent_panel = false;
    bool show_plan_panel = false;
    bool chat_auto_scroll = false;
    bool subagent_autoscroll = false;
    bool plan_auto_scroll = false;
    std::optional<std::string> view_mode;
    std::optional<bool> follow;
    bool operator==(const ViewState& o) const = default;
};

struct BudgetWitness {
    std::map<std::string, std::size_t> thinking_budgets;
    std::size_t default_thinking_budget = 0;
    bool operator==(const BudgetWitness& o) const = default;
};

struct UiSection {
    std::vector<std::string> chat_messages;
    std::string status_line;
    std::vector<SubagentPanel> subagent_panels;
    std::vector<UiJournalRecord> journal;
    ComposerState composer;
    ViewState view;
    BudgetWitness budgets;
    std::string plan_content;
    bool had_active_plan = false;
    std::optional<std::string> active_plan_task;
    std::optional<TimePoint> plan_start;
    std::optional<TimePoint> plan_completed;
    std::string current_thought;
    std::string current_content;
    std::optional<std::string> active_agent;
    std::optional<std::string> steer_sentence_buffer;
    std::uint64_t tokens_in = 0;
    std::uint64_t tokens_out = 0;
    std::uint64_t orchestrator_context_tokens = 0;
    bool abort_armed = false;
    std::optional<TimePoint> abort_armed_at;

    std::vector<std::string> structural_violations() const;
    bool operator==(const UiSection& o) const = default;
};

struct UiFile {
    SectionHeader header;
    UiSection section;
    bool operator==(const UiFile& o) const = default;
};

// Strict JSON codecs (deny_unknown_fields on every durable struct!)
Json to_json(const Manifest& v);
Json to_json(const ManagerFile& v);
Json to_json(const UiFile& v);
Json to_json(const WorkerFile& v);
Json to_json(const MessageRecord& v);
Json to_json(const UiSection& v);

std::optional<Manifest> manifest_from_json_strict(const Json& j, Refusal* refusal_out);
std::optional<ManagerFile> manager_file_from_json_strict(const Json& j, std::string_view member, Refusal* refusal_out);
std::optional<UiFile> ui_file_from_json_strict(const Json& j, std::string_view member, Refusal* refusal_out);
std::optional<WorkerFile> worker_file_from_json_strict(const Json& j, std::string_view member, Refusal* refusal_out);
std::optional<MessageRecord> message_record_from_json_strict(const Json& j, std::string* err_out = nullptr);

// ---------------------------------------------------------------------------
// Manager capture holder (session/manager_capture.rs)
// ---------------------------------------------------------------------------

ManagerSection capture_manager_section(const manager::ContextEngine& engine);
void install_restored_messages(manager::ContextEngine& engine,
                               const std::vector<MessageRecord>& records);
void capture_into_session_state(const manager::ContextEngine& engine);
std::uint64_t record_capture(ManagerSection section);
std::optional<ManagerSection> last_capture();
std::optional<ManagerSection> take_capture();
std::uint64_t capture_count();
void clear_capture();

// ---------------------------------------------------------------------------
// Worker journal mirror & restore installer (session/worker_journal.rs)
// ---------------------------------------------------------------------------

struct WorkerSeed {
    std::string brief;
    std::vector<std::string> snippets;
    std::vector<std::string> image_urls;
    std::vector<std::string> audio_urls;
    bool recursion_granted = false;

    static WorkerSeed from_context(const agents::IsolatedContext& ctx);
    bool operator==(const WorkerSeed& o) const = default;
};

class WorkerJournal {
public:
    WorkerJournal(std::string worker_key, std::uint64_t worker_id_seq_value, std::size_t mirror_cap);

    const std::string& worker_key() const noexcept { return worker_key_; }
    std::uint64_t worker_id_seq_value() const noexcept { return worker_id_seq_value_; }
    std::size_t mirror_cap() const noexcept { return mirror_cap_; }

    void record_seed(const manager::ContextEngine& engine, const WorkerSeed& seed);
    void mirrored_append(const types::Message& msg);
    void mirrored_replace_last(const types::Message& msg);
    void mirrored_collapse(const std::vector<types::Message>& messages);

    std::vector<MessageRecord> snapshot() const;
    std::size_t len() const;
    bool is_empty() const;
    HistorySource history_source() const;
    bool was_truncated() const;
    std::size_t dropped_records() const;
    std::optional<WorkerSeed> seed() const;

    bool is_closed() const noexcept { return closed_.load(std::memory_order_seq_cst); }
    std::uint64_t closed_seq_of() const noexcept { return closed_seq_.load(std::memory_order_seq_cst); }

    std::tuple<std::vector<MessageRecord>, HistorySource, DanglingToolCallState> project_history() const;
    std::optional<NonRestorableNotice> truncation_notice() const;
    std::size_t close();

private:
    struct MirrorState {
        std::vector<MessageRecord> records;
        bool seeded = false;
        std::size_t live_mutations = 0;
        bool truncated = false;
        std::size_t dropped = 0;
        std::optional<WorkerSeed> seed;
    };

    std::string worker_key_;
    std::uint64_t worker_id_seq_value_ = 0;
    std::size_t mirror_cap_ = 1;
    std::atomic<bool> closed_{false};
    std::atomic<std::uint64_t> closed_seq_{0};
    mutable std::mutex mu_;
    MirrorState state_;
};

class JournalCloseGuard {
public:
    explicit JournalCloseGuard(std::shared_ptr<WorkerJournal> journal) : journal_(std::move(journal)) {}
    ~JournalCloseGuard() { if (journal_) journal_->close(); }
    JournalCloseGuard(JournalCloseGuard&&) noexcept = default;
    JournalCloseGuard& operator=(JournalCloseGuard&&) noexcept = default;
    JournalCloseGuard(const JournalCloseGuard&) = delete;
    JournalCloseGuard& operator=(const JournalCloseGuard&) = delete;

    const std::shared_ptr<WorkerJournal>& journal() const noexcept { return journal_; }

private:
    std::shared_ptr<WorkerJournal> journal_;
};

class ScopedWorkerJournal {
public:
    explicit ScopedWorkerJournal(std::shared_ptr<WorkerJournal> journal);
    ~ScopedWorkerJournal();
    ScopedWorkerJournal(const ScopedWorkerJournal&) = delete;
    ScopedWorkerJournal& operator=(const ScopedWorkerJournal&) = delete;

private:
    std::shared_ptr<WorkerJournal> prev_;
};

std::shared_ptr<WorkerJournal> current_journal();
std::shared_ptr<WorkerJournal> open_worker_journal(std::string_view worker_key,
                                                   std::uint64_t worker_id_seq_value,
                                                   std::size_t mirror_cap);
std::shared_ptr<WorkerJournal> registry_get(std::string_view worker_key);
std::vector<std::shared_ptr<WorkerJournal>> registry_snapshot();
std::vector<std::string> registry_keys();
std::size_t registry_len();
std::shared_ptr<WorkerJournal> unregister_worker_journal(std::string_view worker_key);
void clear_worker_journal_registry_for_test();

void mirror_append(manager::ContextEngine& engine, const WorkerJournal* journal, types::Message msg);
void mirror_replace_last(manager::ContextEngine& engine, const WorkerJournal* journal, types::Message msg);
void mirror_collapse(const manager::ContextEngine& engine, const WorkerJournal* journal);
void mirror_append_here(manager::ContextEngine& engine, types::Message msg);
void mirror_replace_last_here(manager::ContextEngine& engine, types::Message msg);
void mirror_collapse_here(const manager::ContextEngine& engine);

WorkerStatus project_status(const orchestrator::WorkerEntry& entry);
WorkerSection project_worker_section(const orchestrator::WorkerEntry& entry,
                                     const WorkerJournal* journal);

struct WorkerRestoreReport {
    std::vector<std::pair<std::string, std::string>> interrupted; // (worker_key, prior_label)
    std::vector<std::string> completed_restored;
    std::vector<std::string> unrecoverable;
    std::size_t completed_dropped_by_ring_cap = 0;
    std::vector<NonRestorableNotice> notices;
    std::vector<std::string> warnings;
};

WorkerRestoreReport install_restored_workers(const std::vector<WorkerSection>& workers,
                                             const IdentityFloors& floors);
std::optional<std::uint64_t> retire_interrupted_worker(std::string_view worker_key);
std::vector<NonRestorableNotice> pending_notice_notices(std::string_view worker_key);
std::vector<NonRestorableNotice> queued_notice_notices(std::string_view worker_key, std::size_t count);
std::string restore_notice(const WorkerRestoreReport& report, const ProcessEnding& ending);
types::Message restore_notice_message(const WorkerRestoreReport& report, const ProcessEnding& ending);

// ---------------------------------------------------------------------------
// Atomic Manifest-Last Committer (session/commit.rs)
// ---------------------------------------------------------------------------

std::filesystem::path manifest_path(const std::filesystem::path& bundle);
std::filesystem::path manager_path(const std::filesystem::path& bundle);
std::filesystem::path ui_path(const std::filesystem::path& bundle);
std::filesystem::path worker_path(const std::filesystem::path& bundle, std::string_view worker_key);
std::string worker_rel_path(std::string_view worker_key);
std::string percent_escape_key(std::string_view worker_key);
std::optional<std::string> percent_unescape(std::string_view escaped, Refusal* refusal_out = nullptr);
std::string staging_name(std::string_view stem, std::uint32_t pid, std::uint32_t nanos, std::uint32_t seq);
bool is_stale_staging_name(std::string_view name, std::uint32_t this_pid);

struct CapturePayload {
    ManagerSection manager;
    std::optional<UiSection> ui;
    std::vector<WorkerSection> workers;
    IdentityFloors identity_floors;
};

struct CommitPolicy {
    std::chrono::milliseconds min_interval{250};
    std::uint64_t max_bundle_bytes = 32ULL * 1024ULL * 1024ULL;
    bool allow_throttled = true;
    bool operator==(const CommitPolicy& o) const = default;
};

struct CommitReport {
    std::vector<std::string> members_written;
    std::size_t members_skipped_identical = 0;
    std::uint64_t manifest_bytes = 0;
    std::size_t orphans_removed = 0;
    std::chrono::milliseconds duration{0};
    bool operator==(const CommitReport& o) const = default;
};

enum class CommitErrorKind {
    Io,
    Serialize,
    Locked,
    Write,
};

struct CommitError {
    CommitErrorKind kind = CommitErrorKind::Io;
    std::filesystem::path path;
    std::string detail;
    std::string message() const;
};

struct LastCommit {
    std::filesystem::path bundle;
    std::string session_id;
    Manifest manifest;
    std::map<std::string, std::tuple<std::uint64_t, std::uint64_t, std::string>> members;
};

class CommitLock {
public:
    class Guard {
    public:
        Guard() = default;
        explicit Guard(CommitLock* lock) : lock_(lock) {}
        ~Guard();
        Guard(Guard&& o) noexcept : lock_(std::exchange(o.lock_, nullptr)) {}
        Guard& operator=(Guard&& o) noexcept;
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        explicit operator bool() const noexcept { return lock_ != nullptr; }

    private:
        CommitLock* lock_ = nullptr;
    };

    std::optional<Guard> try_guard();
    bool mark_dirty();
    bool take_dirty();
    bool in_flight() const;

private:
    friend class Guard;
    mutable std::mutex mu_;
    bool in_flight_ = false;
    bool dirty_ = false;
};

bool size_ceiling_hit(std::uint64_t total_bytes, const CommitPolicy& policy);
ProcessEnding writable_ending(const ProcessEnding& ending);
std::optional<Manifest> last_manifest(const std::filesystem::path& bundle);
std::optional<LastCommit> last_commit_snapshot();
void reset_commit_cache_for_test();

struct WriteBundleResult {
    std::optional<CommitReport> report;
    std::optional<CommitError> error;
    bool is_ok() const noexcept { return report.has_value(); }
};

WriteBundleResult write_bundle(const std::filesystem::path& bundle,
                               std::string_view session_id,
                               const CapturePayload& payload,
                               ProcessEnding ending,
                               const CommitPolicy& policy,
                               CommitLock& lock);

WriteBundleResult rewrite_manifest_ending(const std::filesystem::path& bundle,
                                          ProcessEnding ending,
                                          CommitLock& lock);

// ---------------------------------------------------------------------------
// Verify-Before-Parse Restore Ladder & 2-Pass Normalization (session/restore.rs)
// ---------------------------------------------------------------------------

struct RestoredSession {
    std::string session_id;
    ManagerSection manager;
    UiSection ui;
    std::vector<WorkerSection> workers;
    IdentityFloors identity_floors;
    Manifest manifest;
    std::filesystem::path bundle;
};

enum class RestoreOutcomeKind {
    NoBundle,
    Refused,
    Restored,
    PartiallyRestored,
};

struct RestoreOutcome {
    RestoreOutcomeKind kind = RestoreOutcomeKind::NoBundle;
    std::filesystem::path bundle;
    std::vector<std::filesystem::path> legacy_journals;
    std::vector<std::string> orphan_members;
    std::optional<Refusal> refusal;
    std::optional<RestoredSession> session;
    ProcessEnding ending = ProcessEnding::in_progress();
    std::vector<std::string> unrecoverable_workers;
    RepairReport report;
};

struct RestoreRefusedError {
    Refusal refusal;
    std::filesystem::path bundle;
    std::string display() const { return refusal.display(bundle); }
};

std::size_t pinned_prefix_end_records(const std::vector<MessageRecord>& messages) noexcept;
ProcessEnding derive_ending(const ProcessEnding& ending);
std::optional<Refusal> verify_pins(const ManagerSection& section, PinStage on);
NormalizeReport normalize(std::vector<MessageRecord>& messages,
                          const DanglingToolCallState& recorded_dangling);
RestoreOutcome load_bundle(const std::filesystem::path& bundle);

} // namespace marmel::session

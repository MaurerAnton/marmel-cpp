// SPDX-License-Identifier: AGPL-3.0-only
// In-memory UI transcript journal for interactive sessions and steering replay.
// Rust origin: src/ui/transcript.rs.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "marmel/json.hpp"
#include "marmel/session/session.hpp"

namespace marmel::ui {

enum class UiRecordKind {
    User,
    Assistant,
    SteerResponse,
    ToolCall,
    ToolResult,
    TaskCompleted,
    TaskFailed,
    Status,
};

struct UiRecord {
    UiRecordKind kind = UiRecordKind::Status;
    std::string text;
    std::optional<std::string> content;
    std::optional<std::string> thinking;
    std::string display;
    std::string task_id;
    std::optional<std::string> reason;

    static UiRecord user(std::string t) { UiRecord r; r.kind = UiRecordKind::User; r.text = std::move(t); return r; }
    static UiRecord assistant(std::optional<std::string> c, std::optional<std::string> th) {
        UiRecord r; r.kind = UiRecordKind::Assistant; r.content = std::move(c); r.thinking = std::move(th); return r;
    }
    static UiRecord steer_response(std::string t) { UiRecord r; r.kind = UiRecordKind::SteerResponse; r.text = std::move(t); return r; }
    static UiRecord tool_call(std::string d) { UiRecord r; r.kind = UiRecordKind::ToolCall; r.display = std::move(d); return r; }
    static UiRecord tool_result(std::string d) { UiRecord r; r.kind = UiRecordKind::ToolResult; r.display = std::move(d); return r; }
    static UiRecord task_completed(std::string tid) { UiRecord r; r.kind = UiRecordKind::TaskCompleted; r.task_id = std::move(tid); return r; }
    static UiRecord task_failed(std::string tid, std::optional<std::string> rsn = std::nullopt) {
        UiRecord r; r.kind = UiRecordKind::TaskFailed; r.task_id = std::move(tid); r.reason = std::move(rsn); return r;
    }
    static UiRecord status(std::string t) { UiRecord r; r.kind = UiRecordKind::Status; r.text = std::move(t); return r; }

    Json to_json() const;
    static std::optional<UiRecord> from_json(const Json& j);
    session::UiJournalRecord to_journal_record() const;
    static UiRecord from_journal_record(const session::UiJournalRecord& rec);

    bool operator==(const UiRecord& o) const = default;
};

class UiTranscript {
public:
    UiTranscript() = default;

    const std::vector<UiRecord>& records() const noexcept { return records_; }
    bool is_empty() const noexcept { return records_.empty(); }
    std::size_t len() const noexcept { return records_.size(); }

    void append(UiRecord record) { records_.push_back(std::move(record)); }
    void clear() { records_.clear(); }

    std::vector<std::pair<std::string, std::string>> extract_steering_history() const;

    Json to_json() const;
    static std::optional<UiTranscript> from_json(const Json& j);

    bool operator==(const UiTranscript& o) const = default;

private:
    std::vector<UiRecord> records_;
};

} // namespace marmel::ui

// SPDX-License-Identifier: AGPL-3.0-only
// In-memory UI transcript journal for interactive sessions and steering replay.
// Rust origin: src/ui/transcript.rs.
#include "marmel/ui/transcript.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/orchestrator/steer.hpp"
#include "marmel/text_util.hpp"

namespace marmel::ui {
namespace {

std::string_view trim_left_view(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r' ||
                            s[i] == '\f' || s[i] == '\v')) {
        ++i;
    }
    return s.substr(i);
}

std::string_view trim_right_view(std::string_view s) noexcept {
    std::size_t end = s.size();
    while (end > 0 && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\n' ||
                       s[end - 1] == '\r' || s[end - 1] == '\f' || s[end - 1] == '\v')) {
        --end;
    }
    return s.substr(0, end);
}

std::string_view trim_view(std::string_view s) noexcept {
    return trim_right_view(trim_left_view(s));
}

std::string_view kind_tag(UiRecordKind kind) noexcept {
    switch (kind) {
        case UiRecordKind::User: return "User";
        case UiRecordKind::Assistant: return "Assistant";
        case UiRecordKind::SteerResponse: return "SteerResponse";
        case UiRecordKind::ToolCall: return "ToolCall";
        case UiRecordKind::ToolResult: return "ToolResult";
        case UiRecordKind::TaskCompleted: return "TaskCompleted";
        case UiRecordKind::TaskFailed: return "TaskFailed";
        case UiRecordKind::Status: return "Status";
    }
    return "Status";
}

std::optional<UiRecordKind> kind_from_tag(std::string_view tag) noexcept {
    if (tag == "User") return UiRecordKind::User;
    if (tag == "Assistant") return UiRecordKind::Assistant;
    if (tag == "SteerResponse") return UiRecordKind::SteerResponse;
    if (tag == "ToolCall") return UiRecordKind::ToolCall;
    if (tag == "ToolResult") return UiRecordKind::ToolResult;
    if (tag == "TaskCompleted") return UiRecordKind::TaskCompleted;
    if (tag == "TaskFailed") return UiRecordKind::TaskFailed;
    if (tag == "Status") return UiRecordKind::Status;
    return std::nullopt;
}

std::optional<std::string> opt_string_field(const Json& obj, const std::string& key) {
    const Json* v = obj.get(key);
    if (!v || v->is_null()) return std::nullopt;
    if (!v->is_string()) return std::nullopt;
    return std::string(v->as_string());
}

bool require_string_field(const Json& obj, const std::string& key, std::string& out) {
    const Json* v = obj.get(key);
    if (!v || !v->is_string()) return false;
    out = v->as_string();
    return true;
}

} // namespace

Json UiRecord::to_json() const {
    Json obj = Json::object({});
    obj["type"] = std::string(kind_tag(kind));
    switch (kind) {
        case UiRecordKind::User:
            obj["text"] = text;
            break;
        case UiRecordKind::Assistant:
            if (content.has_value()) {
                obj["content"] = *content;
            }
            if (thinking.has_value()) {
                obj["thinking"] = *thinking;
            }
            break;
        case UiRecordKind::SteerResponse:
            obj["text"] = text;
            break;
        case UiRecordKind::ToolCall:
            obj["display"] = display;
            break;
        case UiRecordKind::ToolResult:
            obj["display"] = display;
            break;
        case UiRecordKind::TaskCompleted:
            obj["task_id"] = task_id;
            break;
        case UiRecordKind::TaskFailed:
            obj["task_id"] = task_id;
            if (reason.has_value()) {
                obj["reason"] = *reason;
            }
            break;
        case UiRecordKind::Status:
            obj["text"] = text;
            break;
    }
    return obj;
}

std::optional<UiRecord> UiRecord::from_json(const Json& j) {
    if (!j.is_object()) return std::nullopt;
    const Json* type_v = j.get("type");
    if (!type_v || !type_v->is_string()) return std::nullopt;
    auto kind_opt = kind_from_tag(type_v->as_string());
    if (!kind_opt) return std::nullopt;

    UiRecord rec;
    rec.kind = *kind_opt;
    switch (rec.kind) {
        case UiRecordKind::User:
        case UiRecordKind::SteerResponse:
        case UiRecordKind::Status:
            if (!require_string_field(j, "text", rec.text)) return std::nullopt;
            return rec;
        case UiRecordKind::Assistant: {
            const Json* c = j.get("content");
            if (c && !c->is_null()) {
                if (!c->is_string()) return std::nullopt;
                rec.content = c->as_string();
            }
            const Json* th = j.get("thinking");
            if (th && !th->is_null()) {
                if (!th->is_string()) return std::nullopt;
                rec.thinking = th->as_string();
            }
            return rec;
        }
        case UiRecordKind::ToolCall:
        case UiRecordKind::ToolResult:
            if (!require_string_field(j, "display", rec.display)) return std::nullopt;
            return rec;
        case UiRecordKind::TaskCompleted:
            if (!require_string_field(j, "task_id", rec.task_id)) return std::nullopt;
            return rec;
        case UiRecordKind::TaskFailed: {
            if (!require_string_field(j, "task_id", rec.task_id)) return std::nullopt;
            const Json* r = j.get("reason");
            if (r && !r->is_null()) {
                if (!r->is_string()) return std::nullopt;
                rec.reason = r->as_string();
            }
            return rec;
        }
    }
    return std::nullopt;
}

session::UiJournalRecord UiRecord::to_journal_record() const {
    session::UiJournalRecord out;
    switch (kind) {
        case UiRecordKind::User: out.kind = session::UiJournalRecordKind::User; break;
        case UiRecordKind::Assistant: out.kind = session::UiJournalRecordKind::Assistant; break;
        case UiRecordKind::SteerResponse: out.kind = session::UiJournalRecordKind::SteerResponse; break;
        case UiRecordKind::ToolCall: out.kind = session::UiJournalRecordKind::ToolCall; break;
        case UiRecordKind::ToolResult: out.kind = session::UiJournalRecordKind::ToolResult; break;
        case UiRecordKind::TaskCompleted: out.kind = session::UiJournalRecordKind::TaskCompleted; break;
        case UiRecordKind::TaskFailed: out.kind = session::UiJournalRecordKind::TaskFailed; break;
        case UiRecordKind::Status: out.kind = session::UiJournalRecordKind::Status; break;
    }
    out.text = text;
    out.content = content;
    out.thinking = thinking;
    out.display = display;
    out.task_id = task_id;
    out.reason = reason;
    return out;
}

UiRecord UiRecord::from_journal_record(const session::UiJournalRecord& rec) {
    UiRecord out;
    switch (rec.kind) {
        case session::UiJournalRecordKind::User: out.kind = UiRecordKind::User; break;
        case session::UiJournalRecordKind::Assistant: out.kind = UiRecordKind::Assistant; break;
        case session::UiJournalRecordKind::SteerResponse: out.kind = UiRecordKind::SteerResponse; break;
        case session::UiJournalRecordKind::ToolCall: out.kind = UiRecordKind::ToolCall; break;
        case session::UiJournalRecordKind::ToolResult: out.kind = UiRecordKind::ToolResult; break;
        case session::UiJournalRecordKind::TaskCompleted: out.kind = UiRecordKind::TaskCompleted; break;
        case session::UiJournalRecordKind::TaskFailed: out.kind = UiRecordKind::TaskFailed; break;
        case session::UiJournalRecordKind::Status: out.kind = UiRecordKind::Status; break;
    }
    out.text = rec.text;
    out.content = rec.content;
    out.thinking = rec.thinking;
    out.display = rec.display;
    out.task_id = rec.task_id;
    out.reason = rec.reason;
    return out;
}

std::vector<std::pair<std::string, std::string>> UiTranscript::extract_steering_history() const {
    std::vector<std::pair<std::string, std::string>> history;
    std::optional<std::string> current_user;

    for (const auto& record : records_) {
        switch (record.kind) {
            case UiRecordKind::User: {
                const std::string_view trimmed = trim_view(record.text);
                const bool is_synthetic =
                    trimmed.starts_with("(SYSTEM NOTICE:") ||
                    trimmed.starts_with("(SYSTEM:") ||
                    trimmed.starts_with("SYSTEM:") ||
                    trimmed.starts_with("[System]") ||
                    trimmed.starts_with("(User steering resulted in subtask");
                if (!is_synthetic) {
                    current_user = record.text;
                }
                break;
            }
            case UiRecordKind::SteerResponse: {
                std::string_view trimmed = trim_view(record.text);
                if (trimmed.starts_with("[Arbitrator]:")) {
                    trimmed = trimmed.substr(std::string_view("[Arbitrator]:").size());
                }
                trimmed = trim_view(trimmed);
                if (trimmed.empty()) {
                    continue;
                }
                const std::string clean_resp(trimmed);

                if (current_user.has_value()) {
                    const std::string& user_q = *current_user;
                    if (!history.empty() && history.back().first == user_q) {
                        if (orchestrator::steer::steering_entry_is_pending(history.back().second)) {
                            history.back().second = clean_resp;
                        } else {
                            history.back().second.push_back('\n');
                            history.back().second.append(clean_resp);
                        }
                    } else {
                        history.emplace_back(user_q, clean_resp);
                    }
                } else {
                    history.emplace_back("User inquiry", clean_resp);
                }
                break;
            }
            default:
                break;
        }
    }
    return history;
}

Json UiTranscript::to_json() const {
    Json arr = Json::array();
    for (const auto& rec : records_) {
        arr.push_back(rec.to_json());
    }
    Json obj = Json::object({});
    obj["records"] = std::move(arr);
    return obj;
}

std::optional<UiTranscript> UiTranscript::from_json(const Json& j) {
    if (!j.is_object()) return std::nullopt;
    const Json* recs = j.get("records");
    if (!recs || !recs->is_array()) return std::nullopt;
    UiTranscript out;
    for (const auto& item : recs->as_array()) {
        auto rec = UiRecord::from_json(item);
        if (!rec) return std::nullopt;
        out.records_.push_back(std::move(*rec));
    }
    return out;
}

} // namespace marmel::ui

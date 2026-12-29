// SPDX-License-Identifier: AGPL-3.0-only
// Strict JSON serialization / deserialization with deny_unknown_fields on EVERY
// durable struct, FNV-1a 64-bit fingerprint, UiSection::structural_violations,
// DanglingToolCallState::observe, and loss-proof MessageRecord wire conversion.
// Rust origin: src/session/format/{mod,envelope,messages,restore,ui,worker}.rs.

#include "marmel/session/session.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/json.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/markers.hpp"
#include "marmel/types.hpp"

namespace marmel::session {
namespace {

// ---------------------------------------------------------------------------
// Strict JSON validation helpers
// ---------------------------------------------------------------------------

bool set_strict_error(Refusal* refusal_out, std::string_view member, RefusalCode code, std::string msg) {
    if (refusal_out) {
        Refusal r;
        r.code = code;
        r.message = std::move(msg);
        if (!member.empty()) {
            r.member = std::string(member);
        }
        *refusal_out = std::move(r);
    }
    return false;
}

bool fail_json(Refusal* refusal_out, std::string_view member, std::string msg) {
    return set_strict_error(refusal_out, member, RefusalCode::Json, std::move(msg));
}

bool deny_unknown_fields(const Json& obj,
                         std::initializer_list<std::string_view> allowed,
                         std::string_view member,
                         Refusal* refusal_out,
                         std::string* err_out = nullptr) {
    if (!obj.is_object()) {
        if (err_out) *err_out = "expected JSON object";
        return fail_json(refusal_out, member, "expected JSON object");
    }
    for (const auto& [key, _] : obj.as_object()) {
        bool found = false;
        for (const auto view : allowed) {
            if (key == view) {
                found = true;
                break;
            }
        }
        if (!found) {
            std::string msg = "unknown field `" + key + "`";
            if (err_out) *err_out = msg;
            return set_strict_error(refusal_out, member, RefusalCode::UnknownField, std::move(msg));
        }
    }
    return true;
}

bool req_string(const Json& obj, const char* key, std::string& out,
                std::string_view member, Refusal* refusal_out, std::string* err_out = nullptr) {
    const Json* v = obj.get(key);
    if (!v) {
        std::string msg = std::string("missing field `") + key + "`";
        if (err_out) *err_out = msg;
        return fail_json(refusal_out, member, std::move(msg));
    }
    if (!v->is_string()) {
        std::string msg = std::string("field `") + key + "` must be a string";
        if (err_out) *err_out = msg;
        return fail_json(refusal_out, member, std::move(msg));
    }
    out = v->as_string();
    return true;
}

bool opt_string_nullable(const Json& obj, const char* key, std::optional<std::string>& out, bool required,
                         std::string_view member, Refusal* refusal_out) {
    const Json* v = obj.get(key);
    if (!v) {
        if (required) {
            return fail_json(refusal_out, member, std::string("missing field `") + key + "`");
        }
        out.reset();
        return true;
    }
    if (v->is_null()) {
        out.reset();
        return true;
    }
    if (!v->is_string()) {
        return fail_json(refusal_out, member, std::string("field `") + key + "` must be string or null");
    }
    out = v->as_string();
    return true;
}

bool req_u64(const Json& obj, const char* key, std::uint64_t& out,
             std::string_view member, Refusal* refusal_out) {
    const Json* v = obj.get(key);
    if (!v) {
        return fail_json(refusal_out, member, std::string("missing field `") + key + "`");
    }
    const auto u = v->as_u64_opt();
    if (!u.has_value()) {
        return fail_json(refusal_out, member, std::string("field `") + key + "` must be an unsigned integer");
    }
    out = *u;
    return true;
}

bool req_u32(const Json& obj, const char* key, std::uint32_t& out,
             std::string_view member, Refusal* refusal_out) {
    std::uint64_t u = 0;
    if (!req_u64(obj, key, u, member, refusal_out)) return false;
    if (u > std::numeric_limits<std::uint32_t>::max()) {
        return fail_json(refusal_out, member, std::string("field `") + key + "` overflows u32");
    }
    out = static_cast<std::uint32_t>(u);
    return true;
}

bool req_u16(const Json& obj, const char* key, std::uint16_t& out,
             std::string_view member, Refusal* refusal_out) {
    std::uint64_t u = 0;
    if (!req_u64(obj, key, u, member, refusal_out)) return false;
    if (u > std::numeric_limits<std::uint16_t>::max()) {
        return fail_json(refusal_out, member, std::string("field `") + key + "` overflows u16");
    }
    out = static_cast<std::uint16_t>(u);
    return true;
}

bool opt_u64_nullable(const Json& obj, const char* key, std::optional<std::uint64_t>& out, bool required,
                      std::string_view member, Refusal* refusal_out) {
    const Json* v = obj.get(key);
    if (!v) {
        if (required) {
            return fail_json(refusal_out, member, std::string("missing field `") + key + "`");
        }
        out.reset();
        return true;
    }
    if (v->is_null()) {
        out.reset();
        return true;
    }
    const auto u = v->as_u64_opt();
    if (!u.has_value()) {
        return fail_json(refusal_out, member, std::string("field `") + key + "` must be an unsigned integer or null");
    }
    out = *u;
    return true;
}

bool req_f64(const Json& obj, const char* key, double& out,
             std::string_view member, Refusal* refusal_out) {
    const Json* v = obj.get(key);
    if (!v) {
        return fail_json(refusal_out, member, std::string("missing field `") + key + "`");
    }
    const auto f = v->as_f64_opt();
    if (!f.has_value()) {
        return fail_json(refusal_out, member, std::string("field `") + key + "` must be a number");
    }
    out = *f;
    return true;
}

bool req_bool(const Json& obj, const char* key, bool& out,
              std::string_view member, Refusal* refusal_out) {
    const Json* v = obj.get(key);
    if (!v) {
        return fail_json(refusal_out, member, std::string("missing field `") + key + "`");
    }
    const auto b = v->as_bool_opt();
    if (!b.has_value()) {
        return fail_json(refusal_out, member, std::string("field `") + key + "` must be a boolean");
    }
    out = *b;
    return true;
}

bool opt_bool_nullable(const Json& obj, const char* key, std::optional<bool>& out, bool required,
                       std::string_view member, Refusal* refusal_out) {
    const Json* v = obj.get(key);
    if (!v) {
        if (required) {
            return fail_json(refusal_out, member, std::string("missing field `") + key + "`");
        }
        out.reset();
        return true;
    }
    if (v->is_null()) {
        out.reset();
        return true;
    }
    const auto b = v->as_bool_opt();
    if (!b.has_value()) {
        return fail_json(refusal_out, member, std::string("field `") + key + "` must be a boolean or null");
    }
    out = *b;
    return true;
}

bool req_string_array(const Json& obj, const char* key, std::vector<std::string>& out, bool required,
                      std::string_view member, Refusal* refusal_out) {
    const Json* v = obj.get(key);
    if (!v) {
        if (required) {
            return fail_json(refusal_out, member, std::string("missing field `") + key + "`");
        }
        out.clear();
        return true;
    }
    if (!v->is_array()) {
        return fail_json(refusal_out, member, std::string("field `") + key + "` must be an array");
    }
    out.clear();
    out.reserve(v->as_array().size());
    for (const auto& elem : v->as_array()) {
        if (!elem.is_string()) {
            return fail_json(refusal_out, member, std::string("elements of `") + key + "` must be strings");
        }
        out.push_back(elem.as_string());
    }
    return true;
}

// ---------------------------------------------------------------------------
// Enum <-> string mappings
// ---------------------------------------------------------------------------

const char* section_kind_str(SectionKind k) noexcept {
    switch (k) {
        case SectionKind::Manager: return "manager";
        case SectionKind::Ui: return "ui";
        case SectionKind::Worker: return "worker";
    }
    return "manager";
}

std::optional<SectionKind> section_kind_from_str(std::string_view s) noexcept {
    if (s == "manager") return SectionKind::Manager;
    if (s == "ui") return SectionKind::Ui;
    if (s == "worker") return SectionKind::Worker;
    return std::nullopt;
}

const char* non_restorable_kind_str(NonRestorableKind k) noexcept {
    switch (k) {
        case NonRestorableKind::CancellationToken: return "cancellationToken";
        case NonRestorableKind::JoinHandle: return "joinHandle";
        case NonRestorableKind::PtyProcess: return "ptyProcess";
        case NonRestorableKind::DropGuard: return "dropGuard";
        case NonRestorableKind::PendingNotice: return "pendingNotice";
        case NonRestorableKind::HarnessStats: return "harnessStats";
        case NonRestorableKind::ToolSchemaCharge: return "toolSchemaCharge";
        case NonRestorableKind::WorkerHistory: return "workerHistory";
        case NonRestorableKind::Other: return "other";
    }
    return "other";
}

std::optional<NonRestorableKind> non_restorable_kind_from_str(std::string_view s) noexcept {
    if (s == "cancellationToken") return NonRestorableKind::CancellationToken;
    if (s == "joinHandle") return NonRestorableKind::JoinHandle;
    if (s == "ptyProcess") return NonRestorableKind::PtyProcess;
    if (s == "dropGuard") return NonRestorableKind::DropGuard;
    if (s == "pendingNotice") return NonRestorableKind::PendingNotice;
    if (s == "harnessStats") return NonRestorableKind::HarnessStats;
    if (s == "toolSchemaCharge") return NonRestorableKind::ToolSchemaCharge;
    if (s == "workerHistory") return NonRestorableKind::WorkerHistory;
    if (s == "other") return NonRestorableKind::Other;
    return std::nullopt;
}

const char* worker_status_str(WorkerStatus s) noexcept {
    switch (s) {
        case WorkerStatus::InProgress: return "inProgress";
        case WorkerStatus::Completed: return "completed";
        case WorkerStatus::Failed: return "failed";
        case WorkerStatus::Aborted: return "aborted";
        case WorkerStatus::Unknown: return "unknown";
        case WorkerStatus::Unrecoverable: return "unrecoverable";
    }
    return "unknown";
}

std::optional<WorkerStatus> worker_status_from_str(std::string_view s) noexcept {
    if (s == "inProgress") return WorkerStatus::InProgress;
    if (s == "completed") return WorkerStatus::Completed;
    if (s == "failed") return WorkerStatus::Failed;
    if (s == "aborted") return WorkerStatus::Aborted;
    if (s == "unknown") return WorkerStatus::Unknown;
    if (s == "unrecoverable") return WorkerStatus::Unrecoverable;
    return std::nullopt;
}

const char* history_source_str(HistorySource s) noexcept {
    switch (s) {
        case HistorySource::LiveMirror: return "liveMirror";
        case HistorySource::SeedOnly: return "seedOnly";
        case HistorySource::NotCaptured: return "notCaptured";
    }
    return "notCaptured";
}

std::optional<HistorySource> history_source_from_str(std::string_view s) noexcept {
    if (s == "liveMirror") return HistorySource::LiveMirror;
    if (s == "seedOnly") return HistorySource::SeedOnly;
    if (s == "notCaptured") return HistorySource::NotCaptured;
    return std::nullopt;
}

std::optional<agents::Agent> agent_from_wire_str(std::string_view s) noexcept {
    return agents::agent_from_str(s);
}

// ---------------------------------------------------------------------------
// TimePoint JSON codec (strict unknown fields)
// ---------------------------------------------------------------------------

Json time_point_to_json(const TimePoint& tp) {
    return Json::object({
        {"elapsed_secs", Json(tp.elapsed_secs)},
        {"wall", Json(tp.wall)},
    });
}

bool time_point_from_json_strict(const Json& j, TimePoint& out,
                                 std::string_view member, Refusal* refusal_out) {
    if (!j.is_object()) {
        return fail_json(refusal_out, member, "TimePoint must be a JSON object");
    }
    if (!deny_unknown_fields(j, {"elapsed_secs", "wall"}, member, refusal_out)) return false;
    if (!req_f64(j, "elapsed_secs", out.elapsed_secs, member, refusal_out)) return false;
    if (!req_string(j, "wall", out.wall, member, refusal_out)) return false;
    return true;
}

// ---------------------------------------------------------------------------
// MessageRecord JSON codec (strict unknown fields, null vs "" preserved)
// ---------------------------------------------------------------------------

bool tool_call_record_from_json_strict(const Json& j, ToolCallRecord& out,
                                       std::string_view member, Refusal* refusal_out, std::string* err_out) {
    if (!j.is_object()) {
        if (err_out) *err_out = "ToolCallRecord must be a JSON object";
        return fail_json(refusal_out, member, "ToolCallRecord must be a JSON object");
    }
    if (!deny_unknown_fields(j, {"id", "type", "function"}, member, refusal_out, err_out)) return false;
    if (!req_string(j, "id", out.id, member, refusal_out, err_out)) return false;

    out.kind = "function";
    if (const Json* k = j.get("type"); k && !k->is_null()) {
        if (!k->is_string()) {
            if (err_out) *err_out = "ToolCallRecord.type must be a string";
            return fail_json(refusal_out, member, "ToolCallRecord.type must be a string");
        }
        out.kind = k->as_string();
    }

    const Json* fn = j.get("function");
    if (!fn) {
        if (err_out) *err_out = "missing field `function`";
        return fail_json(refusal_out, member, "missing field `function` in ToolCallRecord");
    }
    if (!fn->is_object()) {
        if (err_out) *err_out = "ToolCallRecord.function must be a JSON object";
        return fail_json(refusal_out, member, "ToolCallRecord.function must be a JSON object");
    }
    if (!deny_unknown_fields(*fn, {"name", "arguments"}, member, refusal_out, err_out)) return false;
    if (!req_string(*fn, "name", out.function.name, member, refusal_out, err_out)) return false;
    if (!req_string(*fn, "arguments", out.function.arguments, member, refusal_out, err_out)) return false;
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Fingerprint & bundle_dir
// ---------------------------------------------------------------------------

std::uint64_t fingerprint(std::string_view bytes) noexcept {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (unsigned char byte : bytes) {
        hash ^= static_cast<std::uint64_t>(byte);
        hash *= 0x00000100000001b3ULL;
    }
    return hash;
}

std::uint64_t fingerprint(const std::vector<std::uint8_t>& bytes) noexcept {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (std::uint8_t byte : bytes) {
        hash ^= static_cast<std::uint64_t>(byte);
        hash *= 0x00000100000001b3ULL;
    }
    return hash;
}

std::filesystem::path bundle_dir(const manager::Plan& plan) {
    return plan.session_bundle_path();
}

// ---------------------------------------------------------------------------
// Refusal / Notices / RepairReport helpers
// ---------------------------------------------------------------------------

std::string_view refusal_code_label(RefusalCode code) noexcept {
    switch (code) {
        case RefusalCode::FormatVersion: return "formatVersion";
        case RefusalCode::SchemaVersion: return "schemaVersion";
        case RefusalCode::UnknownField: return "unknownField";
        case RefusalCode::Json: return "json";
        case RefusalCode::MissingMember: return "missingMember";
        case RefusalCode::ByteLen: return "byteLen";
        case RefusalCode::Fingerprint: return "fingerprint";
        case RefusalCode::PinViolation: return "pinViolation";
        case RefusalCode::NormalizationUnstable: return "normalizationUnstable";
        case RefusalCode::HeaderManifestDisagreement: return "headerManifestDisagreement";
        case RefusalCode::Io: return "io";
    }
    return "json";
}

std::string Refusal::display(const std::filesystem::path& bundle) const {
    std::string out = "session restore refused [";
    out += refusal_code_label(code);
    out += "]";
    if (member.has_value()) {
        out += " ";
        out += *member;
    }
    out += ": ";
    out += message;
    out += " - the bundle at ";
    out += bundle.string();
    out += " was NOT modified; it is still on disk unchanged";
    return out;
}

bool is_actionable_restore_warning(std::string_view warning) noexcept {
    if (warning.starts_with("regrouped tool result ")) return false;
    if (warning.starts_with("the system prompt this process composed was NOT installed")) return false;
    if (warning.starts_with("worker ") && warning.find(": history ") != std::string_view::npos) return false;
    return true;
}

bool is_actionable_restore_notice(const NonRestorableNotice& notice) noexcept {
    return notice.kind != NonRestorableKind::ToolSchemaCharge &&
           notice.kind != NonRestorableKind::HarnessStats;
}

std::optional<PinWitness> witness_of(const std::vector<MessageRecord>& messages) {
    if (messages.size() < 2) return std::nullopt;
    if (messages[0].role != MessageRecordRole::System ||
        messages[1].role != MessageRecordRole::User) {
        return std::nullopt;
    }
    if (!messages[0].content.has_value() || !messages[1].content.has_value()) {
        return std::nullopt;
    }
    return PinWitness{
        static_cast<std::uint32_t>(messages[0].content->size()),
        static_cast<std::uint32_t>(messages[1].content->size()),
    };
}

std::vector<std::string> identity_floors_sanity_violations(
    const IdentityFloors& floors, const std::vector<WorkerSection>& workers) {
    std::vector<std::string> out;
    for (const auto& w : workers) {
        if (w.worker_id_seq_value >= floors.worker_id_seq_floor) {
            out.push_back("worker " + w.worker_key + " drew WORKER_ID_SEQ " +
                          std::to_string(w.worker_id_seq_value) + " but the manifest floor is " +
                          std::to_string(floors.worker_id_seq_floor));
        }
        if (w.completed_seq.has_value() && *w.completed_seq >= floors.completed_seq_floor) {
            out.push_back("worker " + w.worker_key + " drew COMPLETED_SEQ " +
                          std::to_string(*w.completed_seq) + " but the manifest floor is " +
                          std::to_string(floors.completed_seq_floor));
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// MessageRecord & ToolCallRecord methods
// ---------------------------------------------------------------------------

ToolCallRecord ToolCallRecord::from_wire(const types::ToolCall& tc) {
    ToolCallRecord rec;
    rec.id = tc.id;
    rec.kind = tc.kind;
    rec.function.name = tc.function.name;
    rec.function.arguments = tc.function.arguments;
    return rec;
}

types::ToolCall ToolCallRecord::into_wire() const {
    types::ToolCall tc;
    tc.id = id;
    tc.kind = kind;
    tc.function.name = function.name;
    tc.function.arguments = function.arguments;
    return tc;
}

bool ToolCallRecord::is_malformed() const {
    auto parsed = Json::try_parse(function.arguments);
    if (parsed.has_value() && parsed->is_object()) {
        const Json* err_field = parsed->get("_error");
        if (err_field && err_field->is_string() && err_field->as_string() == "malformed_arguments") {
            return true;
        }
    }
    return false;
}

MessageRecord MessageRecord::from_wire(const types::Message& msg) {
    MessageRecord rec;
    switch (msg.role) {
        case types::MsgRole::System:
            rec.role = MessageRecordRole::System;
            rec.content = msg.content.value_or(std::string{});
            break;
        case types::MsgRole::User:
            rec.role = MessageRecordRole::User;
            rec.content = msg.content.value_or(std::string{});
            break;
        case types::MsgRole::Assistant:
            rec.role = MessageRecordRole::Assistant;
            // Preserve nullopt vs optional<string>("") exactly!
            rec.content = msg.content;
            rec.reasoning_content = msg.reasoning_content;
            rec.tool_calls.reserve(msg.tool_calls.size());
            for (const auto& tc : msg.tool_calls) {
                rec.tool_calls.push_back(ToolCallRecord::from_wire(tc));
            }
            break;
        case types::MsgRole::Tool:
            rec.role = MessageRecordRole::Tool;
            rec.content = msg.content.value_or(std::string{});
            rec.tool_call_id = msg.tool_call_id;
            break;
    }
    return rec;
}

types::Message MessageRecord::into_wire() const {
    switch (role) {
        case MessageRecordRole::System:
            return types::Message::system(content.value_or(std::string{}));
        case MessageRecordRole::User:
            return types::Message::user(content.value_or(std::string{}));
        case MessageRecordRole::Assistant: {
            std::vector<types::ToolCall> calls;
            calls.reserve(tool_calls.size());
            for (const auto& tc : tool_calls) {
                calls.push_back(tc.into_wire());
            }
            // Preserve nullopt vs Some("") exactly!
            return types::Message::assistant(content, reasoning_content, std::move(calls));
        }
        case MessageRecordRole::Tool:
            return types::Message::tool(tool_call_id, content.value_or(std::string{}));
    }
    return types::Message::user(content.value_or(std::string{}));
}

std::string_view MessageRecord::role_str() const noexcept {
    switch (role) {
        case MessageRecordRole::System: return "system";
        case MessageRecordRole::User: return "user";
        case MessageRecordRole::Assistant: return "assistant";
        case MessageRecordRole::Tool: return "tool";
    }
    return "user";
}

std::optional<std::string_view> MessageRecord::content_view() const noexcept {
    if (role == MessageRecordRole::Assistant) {
        if (content.has_value()) return std::string_view(*content);
        return std::nullopt;
    }
    return std::string_view(content.value_or(std::string{}));
}

// ---------------------------------------------------------------------------
// DanglingToolCallState::observe
// ---------------------------------------------------------------------------

DanglingToolCallState DanglingToolCallState::observe(const std::vector<MessageRecord>& messages) {
    struct ParentEntry {
        std::string id;
        std::string name;
        std::string arguments;
    };
    std::vector<ParentEntry> parents;
    std::vector<std::string> results;

    for (const auto& m : messages) {
        if (m.role == MessageRecordRole::Assistant) {
            for (const auto& tc : m.tool_calls) {
                parents.push_back(ParentEntry{tc.id, tc.function.name, tc.function.arguments});
            }
        } else if (m.role == MessageRecordRole::Tool) {
            results.push_back(m.tool_call_id);
        }
    }

    std::vector<std::string> orphans;
    for (const auto& rid : results) {
        bool found = false;
        for (const auto& p : parents) {
            if (p.id == rid) {
                found = true;
                break;
            }
        }
        if (!found) {
            orphans.push_back(rid);
        }
    }
    if (!orphans.empty()) {
        DanglingToolCallState st;
        st.kind = DanglingStateKind::OrphanedResults;
        st.tool_call_ids = std::move(orphans);
        return st;
    }

    std::vector<DanglingCall> dangling;
    for (const auto& p : parents) {
        bool has_result = false;
        for (const auto& rid : results) {
            if (rid == p.id) {
                has_result = true;
                break;
            }
        }
        if (!has_result) {
            DanglingCall dc;
            dc.tool_call_id = p.id;
            dc.function_name = p.name;
            dc.arguments = p.arguments;
            dc.dispatched = false;
            dangling.push_back(std::move(dc));
        }
    }
    if (!dangling.empty()) {
        DanglingToolCallState st;
        st.kind = DanglingStateKind::Dangling;
        st.calls = std::move(dangling);
        return st;
    }

    std::vector<std::string> aborted;
    for (const auto& m : messages) {
        if (m.role == MessageRecordRole::Tool &&
            m.content.has_value() &&
            *m.content == ABORTED_TOOL_RESULT) {
            aborted.push_back(m.tool_call_id);
        }
    }
    if (!aborted.empty()) {
        DanglingToolCallState st;
        st.kind = DanglingStateKind::Healed;
        st.aborted_tool_call_ids = std::move(aborted);
        return st;
    }

    return DanglingToolCallState::balanced();
}

// ---------------------------------------------------------------------------
// UiSection::structural_violations
// ---------------------------------------------------------------------------

namespace {

bool is_utf8_char_boundary(std::string_view s, std::size_t idx) noexcept {
    if (idx > s.size()) return false;
    if (idx == 0 || idx == s.size()) return true;
    return (static_cast<unsigned char>(s[idx]) & 0xC0u) != 0x80u;
}

} // namespace

std::vector<std::string> UiSection::structural_violations() const {
    std::vector<std::string> out;

    if (composer.cursor > composer.input_text.size()) {
        out.push_back("composer.cursor " + std::to_string(composer.cursor) +
                      " is past the end of input_text (" +
                      std::to_string(composer.input_text.size()) + " bytes)");
    } else if (!is_utf8_char_boundary(composer.input_text, composer.cursor)) {
        out.push_back("composer.cursor " + std::to_string(composer.cursor) +
                      " is not on a char boundary of input_text");
    }

    bool focus_ok = false;
    for (const auto p : FOCUSED_PANELS) {
        if (view.focused_panel == p) {
            focus_ok = true;
            break;
        }
    }
    if (!focus_ok) {
        out.push_back("view.focused_panel \"" + view.focused_panel + "\" is not one of [\"chat\", \"input\", \"plan\", \"subagents\"]");
    }

    if (view.view_mode.has_value()) {
        bool mode_ok = false;
        for (const auto mode : VIEW_MODES) {
            if (*view.view_mode == mode) {
                mode_ok = true;
                break;
            }
        }
        if (!mode_ok) {
            out.push_back("view.view_mode \"" + *view.view_mode +
                          "\" is not one of [\"transcript\", \"plan\", \"workers\", \"split\"]");
        }
    }

    if (composer.history_index.has_value() && *composer.history_index >= composer.history.size()) {
        out.push_back("composer.history_index " + std::to_string(*composer.history_index) +
                      " is outside history (" + std::to_string(composer.history.size()) + " entries)");
    }

    if (subagent_panels.empty()) {
        if (view.selected_subagent_idx != 0) {
            out.push_back("view.selected_subagent_idx " +
                          std::to_string(view.selected_subagent_idx) +
                          " must be 0 when there are no panels");
        }
    } else if (view.selected_subagent_idx >= subagent_panels.size()) {
        out.push_back("view.selected_subagent_idx " +
                      std::to_string(view.selected_subagent_idx) +
                      " is outside subagent_panels (" +
                      std::to_string(subagent_panels.size()) + " panels)");
    }

    for (const auto& panel : subagent_panels) {
        if (panel.started_at.has_value() && !panel.started_at->is_sane()) {
            out.push_back("subagent " + panel.name + " started_at is not a sane TimePoint: elapsed_secs=" +
                          std::to_string(panel.started_at->elapsed_secs));
        }
        if (panel.last_activity_at.has_value() && !panel.last_activity_at->is_sane()) {
            out.push_back("subagent " + panel.name + " last_activity_at is not a sane TimePoint: elapsed_secs=" +
                          std::to_string(panel.last_activity_at->elapsed_secs));
        }
    }

    if (plan_start.has_value() && !plan_start->is_sane()) {
        out.push_back("plan_start is not a sane TimePoint: elapsed_secs=" +
                      std::to_string(plan_start->elapsed_secs));
    }
    if (plan_completed.has_value() && !plan_completed->is_sane()) {
        out.push_back("plan_completed is not a sane TimePoint: elapsed_secs=" +
                      std::to_string(plan_completed->elapsed_secs));
    }
    if (abort_armed_at.has_value() && !abort_armed_at->is_sane()) {
        out.push_back("abort_armed_at is not a sane TimePoint: elapsed_secs=" +
                      std::to_string(abort_armed_at->elapsed_secs));
    }

    return out;
}

// ---------------------------------------------------------------------------
// JSON serialization (to_json)
// ---------------------------------------------------------------------------

Json to_json(const MessageRecord& v) {
    Json::Object obj;
    switch (v.role) {
        case MessageRecordRole::System:
            obj["role"] = Json("system");
            obj["content"] = Json(v.content.value_or(std::string{}));
            break;
        case MessageRecordRole::User:
            obj["role"] = Json("user");
            obj["content"] = Json(v.content.value_or(std::string{}));
            break;
        case MessageRecordRole::Assistant:
            obj["role"] = Json("assistant");
            // CRITICAL: nullopt -> JSON null; optional<string>("") -> JSON "".
            if (v.content.has_value()) {
                obj["content"] = Json(*v.content);
            } else {
                obj["content"] = Json(nullptr);
            }
            if (v.reasoning_content.has_value()) {
                obj["reasoning_content"] = Json(*v.reasoning_content);
            }
            if (!v.tool_calls.empty()) {
                Json::Array tcs;
                tcs.reserve(v.tool_calls.size());
                for (const auto& tc : v.tool_calls) {
                    tcs.push_back(Json::object({
                        {"id", Json(tc.id)},
                        {"type", Json(tc.kind)},
                        {"function", Json::object({
                            {"name", Json(tc.function.name)},
                            {"arguments", Json(tc.function.arguments)},
                        })},
                    }));
                }
                obj["tool_calls"] = Json(std::move(tcs));
            }
            break;
        case MessageRecordRole::Tool:
            obj["role"] = Json("tool");
            obj["tool_call_id"] = Json(v.tool_call_id);
            obj["content"] = Json(v.content.value_or(std::string{}));
            break;
    }
    return Json(std::move(obj));
}

namespace {

Json dangling_to_json(const DanglingToolCallState& d) {
    Json::Object obj;
    switch (d.kind) {
        case DanglingStateKind::Balanced:
            obj["state"] = Json("balanced");
            break;
        case DanglingStateKind::Dangling: {
            obj["state"] = Json("dangling");
            Json::Array calls;
            calls.reserve(d.calls.size());
            for (const auto& c : d.calls) {
                calls.push_back(Json::object({
                    {"tool_call_id", Json(c.tool_call_id)},
                    {"function_name", Json(c.function_name)},
                    {"arguments", Json(c.arguments)},
                    {"dispatched", Json(c.dispatched)},
                }));
            }
            obj["calls"] = Json(std::move(calls));
            break;
        }
        case DanglingStateKind::OrphanedResults: {
            obj["state"] = Json("orphanedResults");
            Json::Array ids;
            ids.reserve(d.tool_call_ids.size());
            for (const auto& id : d.tool_call_ids) ids.push_back(Json(id));
            obj["tool_call_ids"] = Json(std::move(ids));
            break;
        }
        case DanglingStateKind::Healed: {
            obj["state"] = Json("healed");
            Json::Array ids;
            ids.reserve(d.aborted_tool_call_ids.size());
            for (const auto& id : d.aborted_tool_call_ids) ids.push_back(Json(id));
            obj["aborted_tool_call_ids"] = Json(std::move(ids));
            break;
        }
    }
    return Json(std::move(obj));
}

Json process_ending_to_json(const ProcessEnding& e) {
    Json::Object obj;
    switch (e.kind) {
        case ProcessEndingKind::InProgress: obj["kind"] = Json("inProgress"); break;
        case ProcessEndingKind::CleanTail: obj["kind"] = Json("cleanTail"); break;
        case ProcessEndingKind::UserAbort: obj["kind"] = Json("userAbort"); break;
        case ProcessEndingKind::Reset: obj["kind"] = Json("reset"); break;
        case ProcessEndingKind::PlanArchived: obj["kind"] = Json("planArchived"); break;
        case ProcessEndingKind::PanicHook: obj["kind"] = Json("panicHook"); break;
        case ProcessEndingKind::Signal:
            obj["kind"] = Json("signal");
            obj["name"] = Json(e.signal_name);
            break;
        case ProcessEndingKind::HardKillInferred: obj["kind"] = Json("hardKillInferred"); break;
    }
    return Json(std::move(obj));
}

Json header_to_json(const SectionHeader& h) {
    return Json::object({
        {"format_version", Json(h.format_version)},
        {"schema_version", Json(h.schema_version)},
        {"session_id", Json(h.session_id)},
        {"kind", Json(section_kind_str(h.kind))},
        {"saved_wall", Json(h.saved_wall)},
        {"saved_elapsed_secs", Json(h.saved_elapsed_secs)},
        {"member_count", Json(h.member_count)},
        {"member_index", Json(h.member_index)},
    });
}

Json non_restorable_notice_to_json(const NonRestorableNotice& n) {
    return Json::object({
        {"kind", Json(non_restorable_kind_str(n.kind))},
        {"subject", Json(n.subject)},
        {"detail", Json(n.detail)},
    });
}

Json ui_journal_record_to_json(const UiJournalRecord& r) {
    Json::Object obj;
    switch (r.kind) {
        case UiJournalRecordKind::User:
            obj["type"] = Json("user");
            obj["text"] = Json(r.text);
            break;
        case UiJournalRecordKind::Assistant:
            obj["type"] = Json("assistant");
            if (r.content.has_value()) obj["content"] = Json(*r.content);
            if (r.thinking.has_value()) obj["thinking"] = Json(*r.thinking);
            break;
        case UiJournalRecordKind::SteerResponse:
            obj["type"] = Json("steerResponse");
            obj["text"] = Json(r.text);
            break;
        case UiJournalRecordKind::ToolCall:
            obj["type"] = Json("toolCall");
            obj["display"] = Json(r.display);
            break;
        case UiJournalRecordKind::ToolResult:
            obj["type"] = Json("toolResult");
            obj["display"] = Json(r.display);
            break;
        case UiJournalRecordKind::TaskCompleted:
            obj["type"] = Json("taskCompleted");
            obj["task_id"] = Json(r.task_id);
            break;
        case UiJournalRecordKind::TaskFailed:
            obj["type"] = Json("taskFailed");
            obj["task_id"] = Json(r.task_id);
            if (r.reason.has_value()) obj["reason"] = Json(*r.reason);
            break;
        case UiJournalRecordKind::Status:
            obj["type"] = Json("status");
            obj["text"] = Json(r.text);
            break;
    }
    return Json(std::move(obj));
}

Json subagent_panel_to_json(const SubagentPanel& p) {
    Json::Object obj;
    obj["name"] = Json(p.name);
    obj["task_id"] = p.task_id.has_value() ? Json(*p.task_id) : Json(nullptr);
    obj["prompt"] = Json(p.prompt);
    Json::Array logs;
    logs.reserve(p.logs.size());
    for (const auto& l : p.logs) logs.push_back(Json(l));
    obj["logs"] = Json(std::move(logs));
    obj["thinking"] = Json(p.thinking);
    obj["content"] = Json(p.content);
    obj["is_active"] = Json(p.is_active);
    obj["context_tokens"] = Json(static_cast<std::uint64_t>(p.context_tokens));
    obj["worked_duration_secs"] = Json(p.worked_duration_secs);
    obj["started_at"] = p.started_at.has_value() ? time_point_to_json(*p.started_at) : Json(nullptr);
    obj["last_activity_at"] = p.last_activity_at.has_value() ? time_point_to_json(*p.last_activity_at) : Json(nullptr);
    obj["turn_thinking"] = p.turn_thinking.has_value() ? Json(*p.turn_thinking) : Json(nullptr);
    obj["is_thinking"] = p.is_thinking.has_value() ? Json(*p.is_thinking) : Json(nullptr);
    if (p.queue.has_value()) {
        obj["queue"] = Json::object({
            {"position", Json(static_cast<std::uint64_t>(p.queue->position))},
            {"of", Json(static_cast<std::uint64_t>(p.queue->of))},
        });
    } else {
        obj["queue"] = Json(nullptr);
    }
    obj["paused"] = Json(p.paused);
    return Json(std::move(obj));
}

} // namespace

Json to_json(const UiSection& v) {
    Json::Object obj;
    {
        Json::Array arr;
        arr.reserve(v.chat_messages.size());
        for (const auto& m : v.chat_messages) arr.push_back(Json(m));
        obj["chat_messages"] = Json(std::move(arr));
    }
    obj["status_line"] = Json(v.status_line);
    {
        Json::Array arr;
        arr.reserve(v.subagent_panels.size());
        for (const auto& p : v.subagent_panels) arr.push_back(subagent_panel_to_json(p));
        obj["subagent_panels"] = Json(std::move(arr));
    }
    {
        Json::Array arr;
        arr.reserve(v.journal.size());
        for (const auto& j : v.journal) arr.push_back(ui_journal_record_to_json(j));
        obj["journal"] = Json(std::move(arr));
    }
    obj["composer"] = Json::object({
        {"input_text", Json(v.composer.input_text)},
        {"cursor", Json(static_cast<std::uint64_t>(v.composer.cursor))},
        {"input_draft", Json(v.composer.input_draft)},
        {"history", [&] {
            Json::Array h;
            h.reserve(v.composer.history.size());
            for (const auto& s : v.composer.history) h.push_back(Json(s));
            return Json(std::move(h));
        }()},
        {"history_index", v.composer.history_index.has_value()
                              ? Json(static_cast<std::uint64_t>(*v.composer.history_index))
                              : Json(nullptr)},
    });
    obj["view"] = Json::object({
        {"chat_scroll", Json(v.view.chat_scroll)},
        {"plan_scroll", Json(v.view.plan_scroll)},
        {"subagent_scroll", Json(v.view.subagent_scroll)},
        {"subagent_list_scroll", Json(v.view.subagent_list_scroll)},
        {"selected_subagent_idx", Json(static_cast<std::uint64_t>(v.view.selected_subagent_idx))},
        {"focused_panel", Json(v.view.focused_panel)},
        {"show_thought", Json(v.view.show_thought)},
        {"show_subagent_panel", Json(v.view.show_subagent_panel)},
        {"show_plan_panel", Json(v.view.show_plan_panel)},
        {"chat_auto_scroll", Json(v.view.chat_auto_scroll)},
        {"subagent_autoscroll", Json(v.view.subagent_autoscroll)},
        {"plan_auto_scroll", Json(v.view.plan_auto_scroll)},
        {"view_mode", v.view.view_mode.has_value() ? Json(*v.view.view_mode) : Json(nullptr)},
        {"follow", v.view.follow.has_value() ? Json(*v.view.follow) : Json(nullptr)},
    });
    {
        Json::Object tb;
        for (const auto& [k, val] : v.budgets.thinking_budgets) {
            tb[k] = Json(static_cast<std::uint64_t>(val));
        }
        obj["budgets"] = Json::object({
            {"thinking_budgets", Json(std::move(tb))},
            {"default_thinking_budget", Json(static_cast<std::uint64_t>(v.budgets.default_thinking_budget))},
        });
    }
    obj["plan_content"] = Json(v.plan_content);
    obj["had_active_plan"] = Json(v.had_active_plan);
    obj["active_plan_task"] = v.active_plan_task.has_value() ? Json(*v.active_plan_task) : Json(nullptr);
    obj["plan_start"] = v.plan_start.has_value() ? time_point_to_json(*v.plan_start) : Json(nullptr);
    obj["plan_completed"] = v.plan_completed.has_value() ? time_point_to_json(*v.plan_completed) : Json(nullptr);
    obj["current_thought"] = Json(v.current_thought);
    obj["current_content"] = Json(v.current_content);
    obj["active_agent"] = v.active_agent.has_value() ? Json(*v.active_agent) : Json(nullptr);
    obj["steer_sentence_buffer"] = v.steer_sentence_buffer.has_value() ? Json(*v.steer_sentence_buffer) : Json(nullptr);
    obj["tokens_in"] = Json(v.tokens_in);
    obj["tokens_out"] = Json(v.tokens_out);
    obj["orchestrator_context_tokens"] = Json(v.orchestrator_context_tokens);
    obj["abort_armed"] = Json(v.abort_armed);
    obj["abort_armed_at"] = v.abort_armed_at.has_value() ? time_point_to_json(*v.abort_armed_at) : Json(nullptr);
    return Json(std::move(obj));
}

Json to_json(const UiFile& v) {
    return Json::object({
        {"header", header_to_json(v.header)},
        {"section", to_json(v.section)},
    });
}

Json to_json(const Manifest& v) {
    Json::Object obj;
    obj["format_version"] = Json(v.format_version);
    obj["schema_version"] = Json(v.schema_version);
    obj["session_id"] = Json(v.session_id);
    obj["committed_wall"] = Json(v.committed_wall);
    obj["anchor_wall"] = Json(v.anchor_wall);
    obj["ending"] = process_ending_to_json(v.ending);
    obj["identity_floors"] = Json::object({
        {"worker_id_seq_floor", Json(v.identity_floors.worker_id_seq_floor)},
        {"completed_seq_floor", Json(v.identity_floors.completed_seq_floor)},
        {"notice_id_floor", Json(v.identity_floors.notice_id_floor)},
    });
    Json::Array members;
    members.reserve(v.members.size());
    for (const auto& m : v.members) {
        members.push_back(Json::object({
            {"kind", Json(section_kind_str(m.kind))},
            {"rel_path", Json(m.rel_path)},
            {"byte_len", Json(m.byte_len)},
            {"fingerprint", Json(m.fingerprint)},
            {"saved_wall", Json(m.saved_wall)},
            {"saved_elapsed_secs", Json(m.saved_elapsed_secs)},
        }));
    }
    obj["members"] = Json(std::move(members));
    return Json(std::move(obj));
}

Json to_json(const ManagerFile& v) {
    Json::Object sec;
    {
        Json::Array msgs;
        msgs.reserve(v.section.messages.size());
        for (const auto& m : v.section.messages) msgs.push_back(to_json(m));
        sec["messages"] = Json(std::move(msgs));
    }
    sec["pinned_prefix_end"] = Json(v.section.pinned_prefix_end);
    sec["pin_witness"] = Json::object({
        {"system_prompt_len", Json(v.section.pin_witness.system_prompt_len)},
        {"goal_len", Json(v.section.pin_witness.goal_len)},
    });
    sec["max_context_tokens"] = Json(static_cast<std::uint64_t>(v.section.max_context_tokens));
    sec["rebirth_advisory_emitted"] = Json(v.section.rebirth_advisory_emitted);
    sec["consecutive_rebirths"] = Json(static_cast<std::uint64_t>(v.section.consecutive_rebirths));
    sec["dangling"] = dangling_to_json(v.section.dangling);
    return Json::object({
        {"header", header_to_json(v.header)},
        {"section", Json(std::move(sec))},
    });
}

Json to_json(const WorkerFile& v) {
    Json::Object sec;
    sec["worker_key"] = Json(v.section.worker_key);
    sec["worker_id_seq_value"] = Json(v.section.worker_id_seq_value);
    sec["role"] = Json(std::string(agents::agent_as_str(v.section.role)));
    sec["task_id"] = v.section.task_id.has_value() ? Json(*v.section.task_id) : Json(nullptr);
    sec["status"] = Json(worker_status_str(v.section.status));
    sec["status_label"] = Json(v.section.status_label);
    sec["started"] = time_point_to_json(v.section.started);
    sec["completed"] = v.section.completed.has_value() ? time_point_to_json(*v.section.completed) : Json(nullptr);
    sec["last_activity"] = v.section.last_activity.has_value() ? time_point_to_json(*v.section.last_activity) : Json(nullptr);
    sec["worked_secs"] = Json(v.section.worked_secs);
    sec["completed_seq"] = v.section.completed_seq.has_value() ? Json(*v.section.completed_seq) : Json(nullptr);
    sec["context_tokens"] = Json(static_cast<std::uint64_t>(v.section.context_tokens));
    sec["last_tokens"] = Json(static_cast<std::uint64_t>(v.section.last_tokens));
    sec["counters"] = Json::object({
        {"implementation_turns", Json(static_cast<std::uint64_t>(v.section.counters.implementation_turns))},
        {"validation_rounds", Json(static_cast<std::uint64_t>(v.section.counters.validation_rounds))},
        {"latest_validator_feedback", v.section.counters.latest_validator_feedback.has_value()
                                           ? Json(*v.section.counters.latest_validator_feedback)
                                           : Json(nullptr)},
    });
    sec["brief"] = Json(v.section.brief);
    auto str_arr = [](const std::vector<std::string>& vec) {
        Json::Array arr;
        arr.reserve(vec.size());
        for (const auto& s : vec) arr.push_back(Json(s));
        return Json(std::move(arr));
    };
    sec["snippets"] = str_arr(v.section.snippets);
    sec["image_urls"] = str_arr(v.section.image_urls);
    sec["audio_urls"] = str_arr(v.section.audio_urls);
    sec["recursion_granted"] = Json(v.section.recursion_granted);
    {
        Json::Array hist;
        hist.reserve(v.section.history.size());
        for (const auto& m : v.section.history) hist.push_back(to_json(m));
        sec["history"] = Json(std::move(hist));
    }
    sec["history_source"] = Json(history_source_str(v.section.history_source));
    sec["dangling"] = dangling_to_json(v.section.dangling);
    sec["unrecoverable_reason"] = v.section.unrecoverable_reason.has_value()
                                      ? Json(*v.section.unrecoverable_reason)
                                      : Json(nullptr);
    {
        Json::Array nr;
        nr.reserve(v.section.non_restorable.size());
        for (const auto& n : v.section.non_restorable) nr.push_back(non_restorable_notice_to_json(n));
        sec["non_restorable"] = Json(std::move(nr));
    }
    return Json::object({
        {"header", header_to_json(v.header)},
        {"section", Json(std::move(sec))},
    });
}

// ---------------------------------------------------------------------------
// Strict JSON deserializers (deny_unknown_fields on EVERY durable struct)
// ---------------------------------------------------------------------------

namespace {

bool process_ending_from_json_strict(const Json& j, ProcessEnding& out,
                                     std::string_view member, Refusal* refusal_out) {
    if (!j.is_object()) return fail_json(refusal_out, member, "ProcessEnding must be an object");
    const Json* kind_j = j.get("kind");
    if (!kind_j || !kind_j->is_string()) {
        return fail_json(refusal_out, member, "ProcessEnding.kind must be a string");
    }
    const std::string kind = kind_j->as_string();
    if (kind == "inProgress") {
        if (!deny_unknown_fields(j, {"kind"}, member, refusal_out)) return false;
        out = ProcessEnding::in_progress();
        return true;
    }
    if (kind == "cleanTail") {
        if (!deny_unknown_fields(j, {"kind"}, member, refusal_out)) return false;
        out = ProcessEnding::clean_tail();
        return true;
    }
    if (kind == "userAbort") {
        if (!deny_unknown_fields(j, {"kind"}, member, refusal_out)) return false;
        out = ProcessEnding::user_abort();
        return true;
    }
    if (kind == "reset") {
        if (!deny_unknown_fields(j, {"kind"}, member, refusal_out)) return false;
        out = ProcessEnding::reset();
        return true;
    }
    if (kind == "planArchived") {
        if (!deny_unknown_fields(j, {"kind"}, member, refusal_out)) return false;
        out = ProcessEnding::plan_archived();
        return true;
    }
    if (kind == "panicHook") {
        if (!deny_unknown_fields(j, {"kind"}, member, refusal_out)) return false;
        out = ProcessEnding::panic_hook();
        return true;
    }
    if (kind == "hardKillInferred") {
        if (!deny_unknown_fields(j, {"kind"}, member, refusal_out)) return false;
        out = ProcessEnding::hard_kill_inferred();
        return true;
    }
    if (kind == "signal") {
        if (!deny_unknown_fields(j, {"kind", "name"}, member, refusal_out)) return false;
        std::string name;
        if (!req_string(j, "name", name, member, refusal_out)) return false;
        out = ProcessEnding::signal(std::move(name));
        return true;
    }
    return fail_json(refusal_out, member, "unknown ProcessEnding kind `" + kind + "`");
}

bool dangling_from_json_strict(const Json& j, DanglingToolCallState& out,
                               std::string_view member, Refusal* refusal_out) {
    if (!j.is_object()) return fail_json(refusal_out, member, "DanglingToolCallState must be an object");
    const Json* state_j = j.get("state");
    if (!state_j || !state_j->is_string()) {
        return fail_json(refusal_out, member, "DanglingToolCallState.state must be a string");
    }
    const std::string st = state_j->as_string();
    if (st == "balanced") {
        if (!deny_unknown_fields(j, {"state"}, member, refusal_out)) return false;
        out = DanglingToolCallState::balanced();
        return true;
    }
    if (st == "dangling") {
        if (!deny_unknown_fields(j, {"state", "calls"}, member, refusal_out)) return false;
        const Json* calls_j = j.get("calls");
        if (!calls_j || !calls_j->is_array()) {
            return fail_json(refusal_out, member, "DanglingToolCallState.calls must be an array");
        }
        out = DanglingToolCallState{};
        out.kind = DanglingStateKind::Dangling;
        out.calls.clear();
        for (const auto& cj : calls_j->as_array()) {
            if (!cj.is_object()) return fail_json(refusal_out, member, "DanglingCall must be an object");
            if (!deny_unknown_fields(cj, {"tool_call_id", "function_name", "arguments", "dispatched"}, member, refusal_out)) {
                return false;
            }
            DanglingCall dc;
            if (!req_string(cj, "tool_call_id", dc.tool_call_id, member, refusal_out)) return false;
            if (!req_string(cj, "function_name", dc.function_name, member, refusal_out)) return false;
            if (!req_string(cj, "arguments", dc.arguments, member, refusal_out)) return false;
            if (!req_bool(cj, "dispatched", dc.dispatched, member, refusal_out)) return false;
            out.calls.push_back(std::move(dc));
        }
        return true;
    }
    if (st == "orphanedResults") {
        if (!deny_unknown_fields(j, {"state", "tool_call_ids"}, member, refusal_out)) return false;
        out = DanglingToolCallState{};
        out.kind = DanglingStateKind::OrphanedResults;
        if (!req_string_array(j, "tool_call_ids", out.tool_call_ids, true, member, refusal_out)) return false;
        return true;
    }
    if (st == "healed") {
        if (!deny_unknown_fields(j, {"state", "aborted_tool_call_ids"}, member, refusal_out)) return false;
        out = DanglingToolCallState{};
        out.kind = DanglingStateKind::Healed;
        if (!req_string_array(j, "aborted_tool_call_ids", out.aborted_tool_call_ids, true, member, refusal_out)) return false;
        return true;
    }
    return fail_json(refusal_out, member, "unknown DanglingToolCallState `" + st + "`");
}

bool section_header_from_json_strict(const Json& j, SectionHeader& out,
                                     std::string_view member, Refusal* refusal_out) {
    if (!j.is_object()) return fail_json(refusal_out, member, "SectionHeader must be an object");
    if (!deny_unknown_fields(j,
                             {"format_version", "schema_version", "session_id", "kind",
                              "saved_wall", "saved_elapsed_secs", "member_count", "member_index"},
                             member, refusal_out)) {
        return false;
    }
    if (!req_u32(j, "format_version", out.format_version, member, refusal_out)) return false;
    if (!req_u32(j, "schema_version", out.schema_version, member, refusal_out)) return false;
    if (!req_string(j, "session_id", out.session_id, member, refusal_out)) return false;
    std::string kind_str;
    if (!req_string(j, "kind", kind_str, member, refusal_out)) return false;
    auto sk = section_kind_from_str(kind_str);
    if (!sk.has_value()) return fail_json(refusal_out, member, "unknown SectionKind `" + kind_str + "`");
    out.kind = *sk;
    if (!req_string(j, "saved_wall", out.saved_wall, member, refusal_out)) return false;
    if (!req_f64(j, "saved_elapsed_secs", out.saved_elapsed_secs, member, refusal_out)) return false;
    if (!req_u32(j, "member_count", out.member_count, member, refusal_out)) return false;
    if (!req_u32(j, "member_index", out.member_index, member, refusal_out)) return false;
    return true;
}

bool non_restorable_notice_from_json_strict(const Json& j, NonRestorableNotice& out,
                                            std::string_view member, Refusal* refusal_out) {
    if (!j.is_object()) return fail_json(refusal_out, member, "NonRestorableNotice must be an object");
    if (!deny_unknown_fields(j, {"kind", "subject", "detail"}, member, refusal_out)) return false;
    std::string kind_str;
    if (!req_string(j, "kind", kind_str, member, refusal_out)) return false;
    auto k = non_restorable_kind_from_str(kind_str);
    if (!k.has_value()) return fail_json(refusal_out, member, "unknown NonRestorableKind `" + kind_str + "`");
    out.kind = *k;
    if (!req_string(j, "subject", out.subject, member, refusal_out)) return false;
    if (!req_string(j, "detail", out.detail, member, refusal_out)) return false;
    return true;
}

bool ui_journal_record_from_json_strict(const Json& j, UiJournalRecord& out,
                                        std::string_view member, Refusal* refusal_out) {
    if (!j.is_object()) return fail_json(refusal_out, member, "UiJournalRecord must be an object");
    const Json* type_j = j.get("type");
    if (!type_j || !type_j->is_string()) {
        return fail_json(refusal_out, member, "UiJournalRecord.type must be a string");
    }
    const std::string ty = type_j->as_string();
    out = UiJournalRecord{};
    if (ty == "user") {
        if (!deny_unknown_fields(j, {"type", "text"}, member, refusal_out)) return false;
        out.kind = UiJournalRecordKind::User;
        return req_string(j, "text", out.text, member, refusal_out);
    }
    if (ty == "assistant") {
        if (!deny_unknown_fields(j, {"type", "content", "thinking"}, member, refusal_out)) return false;
        out.kind = UiJournalRecordKind::Assistant;
        if (!opt_string_nullable(j, "content", out.content, false, member, refusal_out)) return false;
        if (!opt_string_nullable(j, "thinking", out.thinking, false, member, refusal_out)) return false;
        return true;
    }
    if (ty == "steerResponse") {
        if (!deny_unknown_fields(j, {"type", "text"}, member, refusal_out)) return false;
        out.kind = UiJournalRecordKind::SteerResponse;
        return req_string(j, "text", out.text, member, refusal_out);
    }
    if (ty == "toolCall") {
        if (!deny_unknown_fields(j, {"type", "display"}, member, refusal_out)) return false;
        out.kind = UiJournalRecordKind::ToolCall;
        return req_string(j, "display", out.display, member, refusal_out);
    }
    if (ty == "toolResult") {
        if (!deny_unknown_fields(j, {"type", "display"}, member, refusal_out)) return false;
        out.kind = UiJournalRecordKind::ToolResult;
        return req_string(j, "display", out.display, member, refusal_out);
    }
    if (ty == "taskCompleted") {
        if (!deny_unknown_fields(j, {"type", "task_id"}, member, refusal_out)) return false;
        out.kind = UiJournalRecordKind::TaskCompleted;
        return req_string(j, "task_id", out.task_id, member, refusal_out);
    }
    if (ty == "taskFailed") {
        if (!deny_unknown_fields(j, {"type", "task_id", "reason"}, member, refusal_out)) return false;
        out.kind = UiJournalRecordKind::TaskFailed;
        if (!req_string(j, "task_id", out.task_id, member, refusal_out)) return false;
        if (!opt_string_nullable(j, "reason", out.reason, false, member, refusal_out)) return false;
        return true;
    }
    if (ty == "status") {
        if (!deny_unknown_fields(j, {"type", "text"}, member, refusal_out)) return false;
        out.kind = UiJournalRecordKind::Status;
        return req_string(j, "text", out.text, member, refusal_out);
    }
    return fail_json(refusal_out, member, "unknown UiJournalRecord type `" + ty + "`");
}

bool ui_section_from_json_strict(const Json& j, UiSection& out,
                                 std::string_view member, Refusal* refusal_out) {
    if (!j.is_object()) return fail_json(refusal_out, member, "UiSection must be an object");
    if (!deny_unknown_fields(j,
                             {"chat_messages", "status_line", "subagent_panels", "journal",
                              "composer", "view", "budgets", "plan_content", "had_active_plan",
                              "active_plan_task", "plan_start", "plan_completed",
                              "current_thought", "current_content", "active_agent",
                              "steer_sentence_buffer", "tokens_in", "tokens_out",
                              "orchestrator_context_tokens", "abort_armed", "abort_armed_at"},
                             member, refusal_out)) {
        return false;
    }

    out = UiSection{};
    if (!req_string_array(j, "chat_messages", out.chat_messages, true, member, refusal_out)) return false;
    if (!req_string(j, "status_line", out.status_line, member, refusal_out)) return false;

    {
        const Json* panels_j = j.get("subagent_panels");
        if (!panels_j || !panels_j->is_array()) {
            return fail_json(refusal_out, member, "subagent_panels must be an array");
        }
        for (const auto& pj : panels_j->as_array()) {
            if (!pj.is_object()) return fail_json(refusal_out, member, "SubagentPanel must be an object");
            if (!deny_unknown_fields(pj,
                                     {"name", "task_id", "prompt", "logs", "thinking", "content",
                                      "is_active", "context_tokens", "worked_duration_secs",
                                      "started_at", "last_activity_at", "turn_thinking",
                                      "is_thinking", "queue", "paused"},
                                     member, refusal_out)) {
                return false;
            }
            SubagentPanel p;
            if (!req_string(pj, "name", p.name, member, refusal_out)) return false;
            if (!opt_string_nullable(pj, "task_id", p.task_id, true, member, refusal_out)) return false;
            if (!req_string(pj, "prompt", p.prompt, member, refusal_out)) return false;
            if (!req_string_array(pj, "logs", p.logs, true, member, refusal_out)) return false;
            if (!req_string(pj, "thinking", p.thinking, member, refusal_out)) return false;
            if (!req_string(pj, "content", p.content, member, refusal_out)) return false;
            if (!req_bool(pj, "is_active", p.is_active, member, refusal_out)) return false;
            std::uint64_t ct = 0;
            if (!req_u64(pj, "context_tokens", ct, member, refusal_out)) return false;
            p.context_tokens = static_cast<std::size_t>(ct);
            if (!req_f64(pj, "worked_duration_secs", p.worked_duration_secs, member, refusal_out)) return false;

            if (const Json* sa = pj.get("started_at"); sa && !sa->is_null()) {
                TimePoint tp;
                if (!time_point_from_json_strict(*sa, tp, member, refusal_out)) return false;
                p.started_at = std::move(tp);
            }
            if (const Json* la = pj.get("last_activity_at"); la && !la->is_null()) {
                TimePoint tp;
                if (!time_point_from_json_strict(*la, tp, member, refusal_out)) return false;
                p.last_activity_at = std::move(tp);
            }
            if (!opt_string_nullable(pj, "turn_thinking", p.turn_thinking, false, member, refusal_out)) return false;
            if (!opt_bool_nullable(pj, "is_thinking", p.is_thinking, false, member, refusal_out)) return false;
            if (const Json* qj = pj.get("queue"); qj && !qj->is_null()) {
                if (!qj->is_object()) return fail_json(refusal_out, member, "queue must be an object");
                if (!deny_unknown_fields(*qj, {"position", "of"}, member, refusal_out)) return false;
                QueuePanel qp;
                std::uint64_t pos = 0, of = 0;
                if (!req_u64(*qj, "position", pos, member, refusal_out)) return false;
                if (!req_u64(*qj, "of", of, member, refusal_out)) return false;
                qp.position = static_cast<std::size_t>(pos);
                qp.of = static_cast<std::size_t>(of);
                p.queue = qp;
            }
            if (const Json* paused_j = pj.get("paused")) {
                if (!paused_j->is_null()) {
                    if (!req_bool(pj, "paused", p.paused, member, refusal_out)) return false;
                }
            }
            out.subagent_panels.push_back(std::move(p));
        }
    }

    {
        const Json* jr = j.get("journal");
        if (!jr || !jr->is_array()) {
            return fail_json(refusal_out, member, "journal must be an array");
        }
        for (const auto& item : jr->as_array()) {
            UiJournalRecord rec;
            if (!ui_journal_record_from_json_strict(item, rec, member, refusal_out)) return false;
            out.journal.push_back(std::move(rec));
        }
    }

    {
        const Json* cj = j.get("composer");
        if (!cj || !cj->is_object()) {
            return fail_json(refusal_out, member, "composer must be an object");
        }
        if (!deny_unknown_fields(*cj, {"input_text", "cursor", "input_draft", "history", "history_index"},
                                 member, refusal_out)) {
            return false;
        }
        if (!req_string(*cj, "input_text", out.composer.input_text, member, refusal_out)) return false;
        std::uint64_t cur = 0;
        if (!req_u64(*cj, "cursor", cur, member, refusal_out)) return false;
        out.composer.cursor = static_cast<std::size_t>(cur);
        if (!req_string(*cj, "input_draft", out.composer.input_draft, member, refusal_out)) return false;
        if (!req_string_array(*cj, "history", out.composer.history, true, member, refusal_out)) return false;
        std::optional<std::uint64_t> hi;
        if (!opt_u64_nullable(*cj, "history_index", hi, true, member, refusal_out)) return false;
        if (hi.has_value()) out.composer.history_index = static_cast<std::size_t>(*hi);
    }

    {
        const Json* vj = j.get("view");
        if (!vj || !vj->is_object()) {
            return fail_json(refusal_out, member, "view must be an object");
        }
        if (!deny_unknown_fields(*vj,
                                 {"chat_scroll", "plan_scroll", "subagent_scroll", "subagent_list_scroll",
                                  "selected_subagent_idx", "focused_panel", "show_thought",
                                  "show_subagent_panel", "show_plan_panel", "chat_auto_scroll",
                                  "subagent_autoscroll", "plan_auto_scroll", "view_mode", "follow"},
                                 member, refusal_out)) {
            return false;
        }
        if (!req_u16(*vj, "chat_scroll", out.view.chat_scroll, member, refusal_out)) return false;
        if (!req_u16(*vj, "plan_scroll", out.view.plan_scroll, member, refusal_out)) return false;
        if (!req_u16(*vj, "subagent_scroll", out.view.subagent_scroll, member, refusal_out)) return false;
        if (!req_u16(*vj, "subagent_list_scroll", out.view.subagent_list_scroll, member, refusal_out)) return false;
        std::uint64_t sel = 0;
        if (!req_u64(*vj, "selected_subagent_idx", sel, member, refusal_out)) return false;
        out.view.selected_subagent_idx = static_cast<std::size_t>(sel);
        if (!req_string(*vj, "focused_panel", out.view.focused_panel, member, refusal_out)) return false;
        if (!req_bool(*vj, "show_thought", out.view.show_thought, member, refusal_out)) return false;
        if (!req_bool(*vj, "show_subagent_panel", out.view.show_subagent_panel, member, refusal_out)) return false;
        if (const Json* spp = vj->get("show_plan_panel"); spp && !spp->is_null()) {
            if (!req_bool(*vj, "show_plan_panel", out.view.show_plan_panel, member, refusal_out)) return false;
        }
        if (!req_bool(*vj, "chat_auto_scroll", out.view.chat_auto_scroll, member, refusal_out)) return false;
        if (!req_bool(*vj, "subagent_autoscroll", out.view.subagent_autoscroll, member, refusal_out)) return false;
        if (!req_bool(*vj, "plan_auto_scroll", out.view.plan_auto_scroll, member, refusal_out)) return false;
        if (!opt_string_nullable(*vj, "view_mode", out.view.view_mode, false, member, refusal_out)) return false;
        if (!opt_bool_nullable(*vj, "follow", out.view.follow, false, member, refusal_out)) return false;
    }

    {
        const Json* bj = j.get("budgets");
        if (!bj || !bj->is_object()) {
            return fail_json(refusal_out, member, "budgets must be an object");
        }
        if (!deny_unknown_fields(*bj, {"thinking_budgets", "default_thinking_budget"}, member, refusal_out)) return false;
        const Json* tb = bj->get("thinking_budgets");
        if (!tb || !tb->is_object()) {
            return fail_json(refusal_out, member, "budgets.thinking_budgets must be an object");
        }
        out.budgets.thinking_budgets.clear();
        for (const auto& [k, val] : tb->as_object()) {
            auto u = val.as_u64_opt();
            if (!u.has_value()) {
                return fail_json(refusal_out, member, "budgets.thinking_budgets values must be unsigned integers");
            }
            out.budgets.thinking_budgets[k] = static_cast<std::size_t>(*u);
        }
        std::uint64_t dtb = 0;
        if (!req_u64(*bj, "default_thinking_budget", dtb, member, refusal_out)) return false;
        out.budgets.default_thinking_budget = static_cast<std::size_t>(dtb);
    }

    // #[serde(default)] fields:
    if (const Json* p = j.get("plan_content"); p && !p->is_null()) {
        if (!p->is_string()) return fail_json(refusal_out, member, "plan_content must be a string");
        out.plan_content = p->as_string();
    }
    if (const Json* h = j.get("had_active_plan"); h && !h->is_null()) {
        auto b = h->as_bool_opt();
        if (!b.has_value()) return fail_json(refusal_out, member, "had_active_plan must be a bool");
        out.had_active_plan = *b;
    }
    if (!opt_string_nullable(j, "active_plan_task", out.active_plan_task, false, member, refusal_out)) return false;
    if (const Json* ps = j.get("plan_start"); ps && !ps->is_null()) {
        TimePoint tp;
        if (!time_point_from_json_strict(*ps, tp, member, refusal_out)) return false;
        out.plan_start = std::move(tp);
    }
    if (const Json* pc = j.get("plan_completed"); pc && !pc->is_null()) {
        TimePoint tp;
        if (!time_point_from_json_strict(*pc, tp, member, refusal_out)) return false;
        out.plan_completed = std::move(tp);
    }
    if (const Json* ct = j.get("current_thought"); ct && !ct->is_null()) {
        if (!ct->is_string()) return fail_json(refusal_out, member, "current_thought must be a string");
        out.current_thought = ct->as_string();
    }
    if (const Json* cc = j.get("current_content"); cc && !cc->is_null()) {
        if (!cc->is_string()) return fail_json(refusal_out, member, "current_content must be a string");
        out.current_content = cc->as_string();
    }
    if (!opt_string_nullable(j, "active_agent", out.active_agent, false, member, refusal_out)) return false;
    if (!opt_string_nullable(j, "steer_sentence_buffer", out.steer_sentence_buffer, false, member, refusal_out)) return false;
    if (const Json* ti = j.get("tokens_in"); ti && !ti->is_null()) {
        auto u = ti->as_u64_opt();
        if (!u.has_value()) return fail_json(refusal_out, member, "tokens_in must be u64");
        out.tokens_in = *u;
    }
    if (const Json* to = j.get("tokens_out"); to && !to->is_null()) {
        auto u = to->as_u64_opt();
        if (!u.has_value()) return fail_json(refusal_out, member, "tokens_out must be u64");
        out.tokens_out = *u;
    }
    if (const Json* oct = j.get("orchestrator_context_tokens"); oct && !oct->is_null()) {
        auto u = oct->as_u64_opt();
        if (!u.has_value()) return fail_json(refusal_out, member, "orchestrator_context_tokens must be u64");
        out.orchestrator_context_tokens = *u;
    }
    if (const Json* aa = j.get("abort_armed"); aa && !aa->is_null()) {
        auto b = aa->as_bool_opt();
        if (!b.has_value()) return fail_json(refusal_out, member, "abort_armed must be a bool");
        out.abort_armed = *b;
    }
    if (const Json* aat = j.get("abort_armed_at"); aat && !aat->is_null()) {
        TimePoint tp;
        if (!time_point_from_json_strict(*aat, tp, member, refusal_out)) return false;
        out.abort_armed_at = std::move(tp);
    }

    return true;
}

} // namespace

std::optional<ManagerSection> manager_section_from_json_strict(const Json& j,
                                                               std::string_view member,
                                                               Refusal* refusal_out);

std::optional<WorkerSection> worker_section_from_json_strict(const Json& j,
                                                             std::string_view member,
                                                             Refusal* refusal_out);

std::optional<Manifest> manifest_from_json_strict(const Json& j, Refusal* refusal_out) {
    constexpr std::string_view kMember = "manifest.json";
    if (!j.is_object()) {
        fail_json(refusal_out, kMember, "Manifest must be a JSON object");
        return std::nullopt;
    }
    if (!deny_unknown_fields(j,
                             {"format_version", "schema_version", "session_id", "committed_wall",
                              "anchor_wall", "ending", "identity_floors", "members"},
                             kMember, refusal_out)) {
        return std::nullopt;
    }
    Manifest out;
    if (!req_u32(j, "format_version", out.format_version, kMember, refusal_out)) return std::nullopt;
    if (!req_u32(j, "schema_version", out.schema_version, kMember, refusal_out)) return std::nullopt;
    if (!req_string(j, "session_id", out.session_id, kMember, refusal_out)) return std::nullopt;
    if (!req_string(j, "committed_wall", out.committed_wall, kMember, refusal_out)) return std::nullopt;
    if (!req_string(j, "anchor_wall", out.anchor_wall, kMember, refusal_out)) return std::nullopt;

    const Json* ending_j = j.get("ending");
    if (!ending_j) {
        fail_json(refusal_out, kMember, "missing field `ending`");
        return std::nullopt;
    }
    if (!process_ending_from_json_strict(*ending_j, out.ending, kMember, refusal_out)) return std::nullopt;

    const Json* floors_j = j.get("identity_floors");
    if (!floors_j || !floors_j->is_object()) {
        fail_json(refusal_out, kMember, "identity_floors must be an object");
        return std::nullopt;
    }
    if (!deny_unknown_fields(*floors_j, {"worker_id_seq_floor", "completed_seq_floor", "notice_id_floor"},
                             kMember, refusal_out)) {
        return std::nullopt;
    }
    if (!req_u64(*floors_j, "worker_id_seq_floor", out.identity_floors.worker_id_seq_floor, kMember, refusal_out)) return std::nullopt;
    if (!req_u64(*floors_j, "completed_seq_floor", out.identity_floors.completed_seq_floor, kMember, refusal_out)) return std::nullopt;
    if (!req_u64(*floors_j, "notice_id_floor", out.identity_floors.notice_id_floor, kMember, refusal_out)) return std::nullopt;

    const Json* members_j = j.get("members");
    if (!members_j || !members_j->is_array()) {
        fail_json(refusal_out, kMember, "members must be an array");
        return std::nullopt;
    }
    out.members.clear();
    for (const auto& mj : members_j->as_array()) {
        if (!mj.is_object()) {
            fail_json(refusal_out, kMember, "ManifestMember must be an object");
            return std::nullopt;
        }
        if (!deny_unknown_fields(mj,
                                 {"kind", "rel_path", "byte_len", "fingerprint", "saved_wall", "saved_elapsed_secs"},
                                 kMember, refusal_out)) {
            return std::nullopt;
        }
        ManifestMember mm;
        std::string kind_str;
        if (!req_string(mj, "kind", kind_str, kMember, refusal_out)) return std::nullopt;
        auto sk = section_kind_from_str(kind_str);
        if (!sk.has_value()) {
            fail_json(refusal_out, kMember, "unknown SectionKind `" + kind_str + "`");
            return std::nullopt;
        }
        mm.kind = *sk;
        if (!req_string(mj, "rel_path", mm.rel_path, kMember, refusal_out)) return std::nullopt;
        if (!req_u64(mj, "byte_len", mm.byte_len, kMember, refusal_out)) return std::nullopt;
        if (!req_u64(mj, "fingerprint", mm.fingerprint, kMember, refusal_out)) return std::nullopt;
        if (!req_string(mj, "saved_wall", mm.saved_wall, kMember, refusal_out)) return std::nullopt;
        if (!req_f64(mj, "saved_elapsed_secs", mm.saved_elapsed_secs, kMember, refusal_out)) return std::nullopt;
        out.members.push_back(std::move(mm));
    }
    return out;
}

std::optional<MessageRecord> message_record_from_json_strict(const Json& j, std::string* err_out) {
    if (err_out) err_out->clear();
    if (!j.is_object()) {
        if (err_out) *err_out = "MessageRecord must be a JSON object";
        return std::nullopt;
    }
    const Json* role_j = j.get("role");
    if (!role_j || !role_j->is_string()) {
        if (err_out) *err_out = "missing or invalid field `role`";
        return std::nullopt;
    }
    const std::string role = role_j->as_string();
    MessageRecord rec;

    if (role == "system" || role == "user") {
        if (!deny_unknown_fields(j, {"role", "content"}, "", nullptr, err_out)) return std::nullopt;
        rec.role = (role == "system") ? MessageRecordRole::System : MessageRecordRole::User;
        std::string content;
        if (!req_string(j, "content", content, "", nullptr, err_out)) return std::nullopt;
        rec.content = std::move(content);
        return rec;
    }
    if (role == "assistant") {
        if (!deny_unknown_fields(j, {"role", "content", "reasoning_content", "tool_calls"}, "", nullptr, err_out)) {
            return std::nullopt;
        }
        rec.role = MessageRecordRole::Assistant;
        if (const Json* cj = j.get("content")) {
            if (cj->is_null()) {
                rec.content.reset();
            } else if (cj->is_string()) {
                rec.content = cj->as_string();
            } else {
                if (err_out) *err_out = "assistant.content must be string or null";
                return std::nullopt;
            }
        } else {
            rec.content.reset();
        }
        if (const Json* rj = j.get("reasoning_content")) {
            if (rj->is_null()) {
                rec.reasoning_content.reset();
            } else if (rj->is_string()) {
                rec.reasoning_content = rj->as_string();
            } else {
                if (err_out) *err_out = "assistant.reasoning_content must be string or null";
                return std::nullopt;
            }
        }
        if (const Json* tcj = j.get("tool_calls")) {
            if (!tcj->is_null()) {
                if (!tcj->is_array()) {
                    if (err_out) *err_out = "assistant.tool_calls must be an array";
                    return std::nullopt;
                }
                for (const auto& item : tcj->as_array()) {
                    ToolCallRecord tcr;
                    if (!tool_call_record_from_json_strict(item, tcr, "", nullptr, err_out)) {
                        return std::nullopt;
                    }
                    rec.tool_calls.push_back(std::move(tcr));
                }
            }
        }
        return rec;
    }
    if (role == "tool") {
        if (!deny_unknown_fields(j, {"role", "tool_call_id", "content"}, "", nullptr, err_out)) return std::nullopt;
        rec.role = MessageRecordRole::Tool;
        std::string cid, content;
        if (!req_string(j, "tool_call_id", cid, "", nullptr, err_out)) return std::nullopt;
        if (!req_string(j, "content", content, "", nullptr, err_out)) return std::nullopt;
        rec.tool_call_id = std::move(cid);
        rec.content = std::move(content);
        return rec;
    }

    if (err_out) *err_out = "unknown field `role` value `" + role + "`";
    return std::nullopt;
}

std::optional<ManagerSection> manager_section_from_json_strict(const Json& j,
                                                               std::string_view member,
                                                               Refusal* refusal_out) {
    if (!j.is_object()) {
        fail_json(refusal_out, member, "ManagerSection must be an object");
        return std::nullopt;
    }
    if (!deny_unknown_fields(j,
                             {"messages", "pinned_prefix_end", "pin_witness", "max_context_tokens",
                              "rebirth_advisory_emitted", "consecutive_rebirths", "dangling"},
                             member, refusal_out)) {
        return std::nullopt;
    }
    ManagerSection sec;
    const Json* msgs_j = j.get("messages");
    if (!msgs_j || !msgs_j->is_array()) {
        fail_json(refusal_out, member, "ManagerSection.messages must be an array");
        return std::nullopt;
    }
    sec.messages.clear();
    sec.messages.reserve(msgs_j->as_array().size());
    for (const auto& mj : msgs_j->as_array()) {
        std::string err;
        auto rec = message_record_from_json_strict(mj, &err);
        if (!rec.has_value()) {
            if (refusal_out) {
                Refusal r;
                r.code = err.find("unknown field") != std::string::npos
                             ? RefusalCode::UnknownField
                             : RefusalCode::Json;
                r.message = err;
                if (!member.empty()) r.member = std::string(member);
                *refusal_out = std::move(r);
            }
            return std::nullopt;
        }
        sec.messages.push_back(std::move(*rec));
    }
    if (!req_u32(j, "pinned_prefix_end", sec.pinned_prefix_end, member, refusal_out)) return std::nullopt;

    const Json* pw_j = j.get("pin_witness");
    if (!pw_j || !pw_j->is_object()) {
        fail_json(refusal_out, member, "ManagerSection.pin_witness must be an object");
        return std::nullopt;
    }
    if (!deny_unknown_fields(*pw_j, {"system_prompt_len", "goal_len"}, member, refusal_out)) return std::nullopt;
    if (!req_u32(*pw_j, "system_prompt_len", sec.pin_witness.system_prompt_len, member, refusal_out)) return std::nullopt;
    if (!req_u32(*pw_j, "goal_len", sec.pin_witness.goal_len, member, refusal_out)) return std::nullopt;

    std::uint64_t mct = 0;
    if (!req_u64(j, "max_context_tokens", mct, member, refusal_out)) return std::nullopt;
    sec.max_context_tokens = static_cast<std::size_t>(mct);
    if (!req_bool(j, "rebirth_advisory_emitted", sec.rebirth_advisory_emitted, member, refusal_out)) return std::nullopt;
    std::uint64_t cr = 0;
    if (!req_u64(j, "consecutive_rebirths", cr, member, refusal_out)) return std::nullopt;
    sec.consecutive_rebirths = static_cast<std::size_t>(cr);

    const Json* dang_j = j.get("dangling");
    if (!dang_j) {
        fail_json(refusal_out, member, "missing field `dangling`");
        return std::nullopt;
    }
    if (!dangling_from_json_strict(*dang_j, sec.dangling, member, refusal_out)) return std::nullopt;
    return sec;
}

std::optional<ManagerFile> manager_file_from_json_strict(const Json& j, std::string_view member, Refusal* refusal_out) {
    if (!j.is_object()) {
        fail_json(refusal_out, member, "ManagerFile must be an object");
        return std::nullopt;
    }
    if (!deny_unknown_fields(j, {"header", "section"}, member, refusal_out)) return std::nullopt;
    ManagerFile mf;
    const Json* hj = j.get("header");
    if (!hj) {
        fail_json(refusal_out, member, "missing field `header`");
        return std::nullopt;
    }
    if (!section_header_from_json_strict(*hj, mf.header, member, refusal_out)) return std::nullopt;
    const Json* sj = j.get("section");
    if (!sj) {
        fail_json(refusal_out, member, "missing field `section`");
        return std::nullopt;
    }
    auto sec = manager_section_from_json_strict(*sj, member, refusal_out);
    if (!sec.has_value()) return std::nullopt;
    mf.section = std::move(*sec);
    return mf;
}

std::optional<UiFile> ui_file_from_json_strict(const Json& j, std::string_view member, Refusal* refusal_out) {
    if (!j.is_object()) {
        fail_json(refusal_out, member, "UiFile must be an object");
        return std::nullopt;
    }
    if (!deny_unknown_fields(j, {"header", "section"}, member, refusal_out)) return std::nullopt;
    UiFile uf;
    const Json* hj = j.get("header");
    if (!hj) {
        fail_json(refusal_out, member, "missing field `header`");
        return std::nullopt;
    }
    if (!section_header_from_json_strict(*hj, uf.header, member, refusal_out)) return std::nullopt;
    const Json* sj = j.get("section");
    if (!sj) {
        fail_json(refusal_out, member, "missing field `section`");
        return std::nullopt;
    }
    if (!ui_section_from_json_strict(*sj, uf.section, member, refusal_out)) return std::nullopt;
    return uf;
}

std::optional<WorkerSection> worker_section_from_json_strict(const Json& j,
                                                             std::string_view member,
                                                             Refusal* refusal_out) {
    if (!j.is_object()) {
        fail_json(refusal_out, member, "WorkerSection must be an object");
        return std::nullopt;
    }
    if (!deny_unknown_fields(j,
                             {"worker_key", "worker_id_seq_value", "role", "task_id", "status",
                              "status_label", "started", "completed", "last_activity", "worked_secs",
                              "completed_seq", "context_tokens", "last_tokens", "counters", "brief",
                              "snippets", "image_urls", "audio_urls", "recursion_granted",
                              "history", "history_source", "dangling", "unrecoverable_reason",
                              "non_restorable"},
                             member, refusal_out)) {
        return std::nullopt;
    }
    WorkerSection sec;
    if (!req_string(j, "worker_key", sec.worker_key, member, refusal_out)) return std::nullopt;
    if (!req_u64(j, "worker_id_seq_value", sec.worker_id_seq_value, member, refusal_out)) return std::nullopt;

    std::string role_str;
    if (!req_string(j, "role", role_str, member, refusal_out)) return std::nullopt;
    auto role = agent_from_wire_str(role_str);
    if (!role.has_value()) {
        fail_json(refusal_out, member, "unknown Agent role `" + role_str + "`");
        return std::nullopt;
    }
    sec.role = *role;

    if (!opt_string_nullable(j, "task_id", sec.task_id, true, member, refusal_out)) return std::nullopt;

    std::string status_str;
    if (!req_string(j, "status", status_str, member, refusal_out)) return std::nullopt;
    auto ws = worker_status_from_str(status_str);
    if (!ws.has_value()) {
        fail_json(refusal_out, member, "unknown WorkerStatus `" + status_str + "`");
        return std::nullopt;
    }
    sec.status = *ws;
    if (!req_string(j, "status_label", sec.status_label, member, refusal_out)) return std::nullopt;

    const Json* started_j = j.get("started");
    if (!started_j) {
        fail_json(refusal_out, member, "missing field `started`");
        return std::nullopt;
    }
    if (!time_point_from_json_strict(*started_j, sec.started, member, refusal_out)) return std::nullopt;

    if (const Json* comp = j.get("completed"); comp && !comp->is_null()) {
        TimePoint tp;
        if (!time_point_from_json_strict(*comp, tp, member, refusal_out)) return std::nullopt;
        sec.completed = std::move(tp);
    } else if (!comp) {
        fail_json(refusal_out, member, "missing field `completed`");
        return std::nullopt;
    }
    if (const Json* la = j.get("last_activity"); la && !la->is_null()) {
        TimePoint tp;
        if (!time_point_from_json_strict(*la, tp, member, refusal_out)) return std::nullopt;
        sec.last_activity = std::move(tp);
    } else if (!la) {
        fail_json(refusal_out, member, "missing field `last_activity`");
        return std::nullopt;
    }

    if (!req_f64(j, "worked_secs", sec.worked_secs, member, refusal_out)) return std::nullopt;
    if (!opt_u64_nullable(j, "completed_seq", sec.completed_seq, true, member, refusal_out)) return std::nullopt;

    std::uint64_t ct = 0, lt = 0;
    if (!req_u64(j, "context_tokens", ct, member, refusal_out)) return std::nullopt;
    if (!req_u64(j, "last_tokens", lt, member, refusal_out)) return std::nullopt;
    sec.context_tokens = static_cast<std::size_t>(ct);
    sec.last_tokens = static_cast<std::size_t>(lt);

    {
        const Json* cj = j.get("counters");
        if (!cj || !cj->is_object()) {
            fail_json(refusal_out, member, "counters must be an object");
            return std::nullopt;
        }
        if (!deny_unknown_fields(*cj, {"implementation_turns", "validation_rounds", "latest_validator_feedback"},
                                 member, refusal_out)) {
            return std::nullopt;
        }
        std::uint64_t it = 0, vr = 0;
        if (!req_u64(*cj, "implementation_turns", it, member, refusal_out)) return std::nullopt;
        if (!req_u64(*cj, "validation_rounds", vr, member, refusal_out)) return std::nullopt;
        sec.counters.implementation_turns = static_cast<std::size_t>(it);
        sec.counters.validation_rounds = static_cast<std::size_t>(vr);
        if (!opt_string_nullable(*cj, "latest_validator_feedback", sec.counters.latest_validator_feedback, true, member, refusal_out)) {
            return std::nullopt;
        }
    }

    if (!req_string(j, "brief", sec.brief, member, refusal_out)) return std::nullopt;
    if (!req_string_array(j, "snippets", sec.snippets, true, member, refusal_out)) return std::nullopt;
    if (!req_string_array(j, "image_urls", sec.image_urls, true, member, refusal_out)) return std::nullopt;
    if (!req_string_array(j, "audio_urls", sec.audio_urls, true, member, refusal_out)) return std::nullopt;
    if (!req_bool(j, "recursion_granted", sec.recursion_granted, member, refusal_out)) return std::nullopt;

    {
        const Json* hist_j = j.get("history");
        if (!hist_j || !hist_j->is_array()) {
            fail_json(refusal_out, member, "history must be an array");
            return std::nullopt;
        }
        sec.history.clear();
        sec.history.reserve(hist_j->as_array().size());
        for (const auto& mj : hist_j->as_array()) {
            std::string err;
            auto rec = message_record_from_json_strict(mj, &err);
            if (!rec.has_value()) {
                if (refusal_out) {
                    Refusal r;
                    r.code = err.find("unknown field") != std::string::npos
                                 ? RefusalCode::UnknownField
                                 : RefusalCode::Json;
                    r.message = err;
                    if (!member.empty()) r.member = std::string(member);
                    *refusal_out = std::move(r);
                }
                return std::nullopt;
            }
            sec.history.push_back(std::move(*rec));
        }
    }

    std::string hs_str;
    if (!req_string(j, "history_source", hs_str, member, refusal_out)) return std::nullopt;
    auto hs = history_source_from_str(hs_str);
    if (!hs.has_value()) {
        fail_json(refusal_out, member, "unknown HistorySource `" + hs_str + "`");
        return std::nullopt;
    }
    sec.history_source = *hs;

    const Json* dang_j = j.get("dangling");
    if (!dang_j) {
        fail_json(refusal_out, member, "missing field `dangling`");
        return std::nullopt;
    }
    if (!dangling_from_json_strict(*dang_j, sec.dangling, member, refusal_out)) return std::nullopt;

    if (!opt_string_nullable(j, "unrecoverable_reason", sec.unrecoverable_reason, true, member, refusal_out)) {
        return std::nullopt;
    }

    {
        const Json* nr_j = j.get("non_restorable");
        if (!nr_j || !nr_j->is_array()) {
            fail_json(refusal_out, member, "non_restorable must be an array");
            return std::nullopt;
        }
        sec.non_restorable.clear();
        for (const auto& nj : nr_j->as_array()) {
            NonRestorableNotice n;
            if (!non_restorable_notice_from_json_strict(nj, n, member, refusal_out)) return std::nullopt;
            sec.non_restorable.push_back(std::move(n));
        }
    }
    return sec;
}

std::optional<WorkerFile> worker_file_from_json_strict(const Json& j, std::string_view member, Refusal* refusal_out) {
    if (!j.is_object()) {
        fail_json(refusal_out, member, "WorkerFile must be an object");
        return std::nullopt;
    }
    if (!deny_unknown_fields(j, {"header", "section"}, member, refusal_out)) return std::nullopt;
    WorkerFile wf;
    const Json* hj = j.get("header");
    if (!hj) {
        fail_json(refusal_out, member, "missing field `header`");
        return std::nullopt;
    }
    if (!section_header_from_json_strict(*hj, wf.header, member, refusal_out)) return std::nullopt;
    const Json* sj = j.get("section");
    if (!sj) {
        fail_json(refusal_out, member, "missing field `section`");
        return std::nullopt;
    }
    auto sec = worker_section_from_json_strict(*sj, member, refusal_out);
    if (!sec.has_value()) return std::nullopt;
    wf.section = std::move(*sec);
    return wf;
}

} // namespace marmel::session

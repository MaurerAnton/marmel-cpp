// SPDX-License-Identifier: AGPL-3.0-only
// Single owner of the mission-marker grammar (MISSION COMPLETE / FAILED /
// REPLAN REQUIRED), precedence rules, revocation rewriting, and failure-verdict
// vocabulary.
// Rust origin: src/markers.rs.
#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>

namespace marmel::markers {

inline constexpr std::string_view MARKER_COMPLETE = "MISSION COMPLETE";
inline constexpr std::string_view MARKER_FAILED = "FAILED";
inline constexpr std::string_view MARKER_REPLAN = "REPLAN REQUIRED";
inline constexpr std::string_view REVOCATION_TOKEN = "REVOKED";
inline constexpr std::string_view ABORT_REASON = "aborted";
inline constexpr std::string_view FAILED_PAREN_PREFIX = "FAILED (";
inline constexpr std::string_view FAILED_COLON_PREFIX = "FAILED:";

enum class MissionMarkerKind {
    Complete,
    Failed,
    Replan,
};

struct MissionMarker {
    MissionMarkerKind kind = MissionMarkerKind::Complete;
    std::optional<std::string> task_id; // populated for Complete
    std::string reason;                 // populated for Failed / Replan

    static MissionMarker make_complete(std::optional<std::string> tid = std::nullopt) {
        MissionMarker m;
        m.kind = MissionMarkerKind::Complete;
        m.task_id = std::move(tid);
        return m;
    }
    static MissionMarker make_failed(std::string r) {
        MissionMarker m;
        m.kind = MissionMarkerKind::Failed;
        m.reason = std::move(r);
        return m;
    }
    static MissionMarker make_replan(std::string r) {
        MissionMarker m;
        m.kind = MissionMarkerKind::Replan;
        m.reason = std::move(r);
        return m;
    }

    static std::optional<MissionMarker> parse(std::string_view text);
    static std::optional<MissionMarker> resolve(const std::optional<MissionMarker>& explicit_marker,
                                                std::string_view body);

    bool is_complete() const noexcept { return kind == MissionMarkerKind::Complete; }
    bool is_failure() const noexcept {
        return kind == MissionMarkerKind::Failed || kind == MissionMarkerKind::Replan;
    }

    std::string label() const {
        switch (kind) {
            case MissionMarkerKind::Complete: return "Complete";
            case MissionMarkerKind::Failed: return "Failed";
            case MissionMarkerKind::Replan: return "Replan";
        }
        return "Unknown";
    }

    bool operator==(const MissionMarker& o) const = default;
};

enum class ReasonShape {
    Parenthesis,
    ColonLine,
    OptionalParenThenColonLine,
};

struct FailureVerdict {
    std::string_view prefix;
    ReasonShape shape;
};

inline constexpr std::array<FailureVerdict, 3> FAILURE_VERDICTS = {{
    {MARKER_REPLAN, ReasonShape::OptionalParenThenColonLine},
    {FAILED_PAREN_PREFIX, ReasonShape::Parenthesis},
    {FAILED_COLON_PREFIX, ReasonShape::ColonLine},
}};

inline constexpr std::array<std::string_view, 7> FAILURE_VERDICT_WORDS = {
    "REJECTED",
    "REJECT",
    "FAIL",
    "FAILED",
    "DECLINED",
    "DECLINE",
    "DISAPPROVED",
};

inline constexpr std::array<std::string_view, 3> FAILURE_PROSE_CUES = {
    "REJECT",
    "FAILED",
    "FAILURE",
};

inline constexpr std::array<std::string_view, 1> FAILURE_WORD_STEMS = {
    "fail",
};

bool contains_failed_marker(std::string_view upper);
std::string decorated(std::string_view marker, std::string_view task_id);
std::string failed_trailer(std::string_view context);
std::string aborted_deliverable(std::string_view context);

bool has_complete_marker(std::string_view text);
bool has_replan_marker(std::string_view text);
bool has_failure_marker(std::string_view text);
bool has_terminal_marker(std::string_view text);
bool starts_with_complete(std::string_view text);
bool has_revocation_marker(std::string_view text);

std::optional<std::string_view> failure_reason(std::string_view text);
bool is_failure_verdict_word(std::string_view value);
bool has_failure_verdict_cue(std::string_view upper);
bool has_failure_word(std::string_view text);
std::string revoke_completion(std::string_view text);

} // namespace marmel::markers

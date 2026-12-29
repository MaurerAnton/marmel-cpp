// SPDX-License-Identifier: AGPL-3.0-only
// Single owner of the mission-marker grammar, precedence table, revocation
// rewriting, and failure-verdict vocabulary.
// Rust origin: src/markers.rs.

#include "marmel/markers.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

#include "marmel/plan_parse.hpp"
#include "marmel/regex_util.hpp"
#include "marmel/text_util.hpp"

namespace marmel::markers {

namespace {

inline constexpr std::array<std::string_view, 3> BENIGN_FAILURE_COUNTERS = {
    "0 TESTS FAILED",
    "0 TEST FAILED",
    "0 FAILED",
};

const regex::Regex& negated_before_re() {
    static const regex::Regex re(
        R"((?i)\b(?:not|no|never|without|cannot|can\s*not|don'?t|didn'?t|doesn'?t|won'?t|woul'?d\s*not|omit(?:s|ted|ting)?|missing|lacks?|lacking|absent)\b[^.!?\n]{0,30}$)");
    return re;
}

enum class InternalKind {
    Replan,
    Failed,
    Complete,
};

enum class Placement {
    LineStart,
    TerminalLine,
    Embedded,
};

struct Occurrence {
    InternalKind kind = InternalKind::Complete;
    std::size_t start = 0;
    std::size_t end = 0;
    Placement placement = Placement::Embedded;
    bool negated = false;
    bool verdict_shaped = false;
};

struct LineMap {
    std::vector<std::size_t> starts;
    std::size_t terminal_line = 0;
};

std::string sanitize_failure_counters(std::string_view upper) {
    std::string out(upper);
    for (std::string_view phrase : BENIGN_FAILURE_COUNTERS) {
        std::size_t pos = 0;
        while ((pos = out.find(phrase, pos)) != std::string::npos) {
            out.replace(pos, phrase.size(), phrase.size(), ' ');
            pos += phrase.size();
        }
    }
    return out;
}

std::vector<std::pair<std::size_t, std::size_t>> find_all(std::string_view hay,
                                                          std::string_view needle) {
    std::vector<std::pair<std::size_t, std::size_t>> out;
    if (needle.empty()) return out;
    std::size_t from = 0;
    while (from < hay.size()) {
        std::size_t rel = hay.find(needle, from);
        if (rel == std::string_view::npos) break;
        std::size_t end = rel + needle.size();
        out.emplace_back(rel, end);
        from = end;
    }
    return out;
}

LineMap build_line_map(std::string_view text) {
    LineMap map;
    map.starts.push_back(0);
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n') {
            map.starts.push_back(i + 1);
        }
    }
    for (std::size_t i = 0; i < map.starts.size(); ++i) {
        std::size_t line_start = map.starts[i];
        std::size_t line_end = (i + 1 < map.starts.size()) ? map.starts[i + 1] : text.size();
        if (!text_util::trim(text.substr(line_start, line_end - line_start)).empty()) {
            map.terminal_line = i;
        }
    }
    return map;
}

Placement placement_of(std::size_t pos, const LineMap& map, std::string_view sanitized) {
    auto it = std::upper_bound(map.starts.begin(), map.starts.end(), pos);
    std::size_t idx = (it == map.starts.begin()) ? 0 : static_cast<std::size_t>((it - map.starts.begin()) - 1);
    std::size_t line_start = map.starts[idx];
    if (text_util::trim(sanitized.substr(line_start, pos - line_start)).empty()) {
        return Placement::LineStart;
    }
    if (idx == map.terminal_line) {
        return Placement::TerminalLine;
    }
    return Placement::Embedded;
}

bool negated_before(std::string_view sanitized, std::size_t start) {
    std::size_t win = (start > 64) ? (start - 64) : 0;
    while (win < start && !text_util::is_char_boundary(sanitized, win)) {
        ++win;
    }
    return negated_before_re().is_match(sanitized.substr(win, start - win));
}

bool verdict_shaped(std::string_view sanitized, std::size_t end) {
    std::string_view rest = text_util::trim_start(sanitized.substr(end));
    return !rest.empty() && (rest.front() == ':' || rest.front() == '(');
}

bool whole_marker_token(std::string_view sanitized, std::size_t end) {
    if (end >= sanitized.size()) return true;
    std::size_t pos = end;
    char32_t next = text_util::next_utf8_codepoint(sanitized, pos);
    if (next == U'_') return false;
    if ((next >= U'a' && next <= U'z') || (next >= U'A' && next <= U'Z') ||
        (next >= U'0' && next <= U'9')) {
        return false;
    }
    return true;
}

std::vector<Occurrence> scan_occurrences(std::string_view text) {
    std::string upper = text_util::to_ascii_upper(text);
    std::string hay = sanitize_failure_counters(upper);
    LineMap map = build_line_map(text);

    std::vector<Occurrence> out;
    const std::pair<InternalKind, std::string_view> tokens[] = {
        {InternalKind::Replan, MARKER_REPLAN},
        {InternalKind::Failed, MARKER_FAILED},
        {InternalKind::Complete, MARKER_COMPLETE},
    };
    for (const auto& [kind, token] : tokens) {
        for (const auto& [s, e] : find_all(hay, token)) {
            out.push_back(Occurrence{
                kind,
                s,
                e,
                placement_of(s, map, hay),
                negated_before(hay, s),
                kind == InternalKind::Failed && verdict_shaped(hay, e),
            });
        }
    }
    return out;
}

int placement_rank(Placement p) noexcept {
    switch (p) {
        case Placement::LineStart: return 0;
        case Placement::TerminalLine: return 1;
        case Placement::Embedded: return 2;
    }
    return 2;
}

std::optional<std::string> bound_task_id(std::string_view text, const Occurrence& o) {
    std::size_t rel_nl = text.find('\n', o.end);
    std::size_t line_end = (rel_nl == std::string_view::npos) ? text.size() : rel_nl;
    std::size_t window_end = std::max(o.end, std::min(line_end, o.end + 120));
    window_end = text_util::floor_char_boundary(text, window_end);
    return plan_parse::find_task_id_token(text.substr(o.start, window_end - o.start));
}

std::optional<std::string> first_bound_task_id(std::string_view text,
                                               const std::vector<const Occurrence*>& cands) {
    for (const Occurrence* o : cands) {
        if (auto tid = bound_task_id(text, *o)) {
            return tid;
        }
    }
    return std::nullopt;
}

std::string_view first_non_empty_line(std::string_view text) {
    std::size_t pos = 0;
    while (pos <= text.size()) {
        std::size_t nl = text.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
                                    ? text.substr(pos)
                                    : text.substr(pos, nl - pos);
        if (!text_util::trim(line).empty()) {
            return line;
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return {};
}

} // namespace

std::optional<MissionMarker> MissionMarker::parse(std::string_view text) {
    auto occs = scan_occurrences(text);
    if (occs.empty()) return std::nullopt;

    // Row 2: REPLAN REQUIRED outranks everything
    for (const auto& o : occs) {
        if (o.kind == InternalKind::Replan) {
            return MissionMarker::make_replan(std::string(text));
        }
    }

    // Row 3: Authoritative FAILED (LineStart or verdict-shaped FAILED: / FAILED ()
    for (const auto& o : occs) {
        if (o.kind == InternalKind::Failed &&
            (o.placement == Placement::LineStart || o.verdict_shaped)) {
            return MissionMarker::make_failed(std::string(text));
        }
    }

    // Row 4: Authoritative non-negated MISSION COMPLETE (LineStart or TerminalLine)
    std::vector<const Occurrence*> authoritative;
    for (const auto& o : occs) {
        if (o.kind == InternalKind::Complete && !o.negated &&
            (o.placement == Placement::LineStart || o.placement == Placement::TerminalLine)) {
            authoritative.push_back(&o);
        }
    }
    if (!authoritative.empty()) {
        const Occurrence* best = *std::min_element(
            authoritative.begin(), authoritative.end(),
            [](const Occurrence* a, const Occurrence* b) {
                return placement_rank(a->placement) < placement_rank(b->placement);
            });
        auto tid = bound_task_id(text, *best);
        if (!tid) tid = first_bound_task_id(text, authoritative);
        return MissionMarker::make_complete(std::move(tid));
    }

    // Row 5: Any remaining FAILED beats embedded/negated MISSION COMPLETE
    for (const auto& o : occs) {
        if (o.kind == InternalKind::Failed) {
            return MissionMarker::make_failed(std::string(text));
        }
    }

    // Row 6: Non-negated embedded MISSION COMPLETE with zero failure signals
    std::vector<const Occurrence*> mentions;
    for (const auto& o : occs) {
        if (o.kind == InternalKind::Complete && !o.negated) {
            mentions.push_back(&o);
        }
    }
    if (!mentions.empty()) {
        auto tid = bound_task_id(text, *mentions[0]);
        if (!tid) tid = first_bound_task_id(text, mentions);
        return MissionMarker::make_complete(std::move(tid));
    }

    return std::nullopt;
}

std::optional<MissionMarker> MissionMarker::resolve(const std::optional<MissionMarker>& explicit_marker,
                                                    std::string_view body) {
    if (explicit_marker.has_value()) return explicit_marker;
    return MissionMarker::parse(body);
}

bool contains_failed_marker(std::string_view upper) {
    return sanitize_failure_counters(upper).find(MARKER_FAILED) != std::string::npos;
}

std::string decorated(std::string_view marker, std::string_view task_id) {
    return std::string(marker) + " (" + std::string(task_id) + ")";
}

std::string failed_trailer(std::string_view context) {
    return std::string(MARKER_FAILED) + " (" + std::string(context) + ")";
}

std::string aborted_deliverable(std::string_view context) {
    return "Task " + std::string(context) + ".\n\n" + failed_trailer(ABORT_REASON);
}

bool has_complete_marker(std::string_view text) {
    return text_util::to_ascii_upper(text).find(MARKER_COMPLETE) != std::string::npos;
}

bool has_replan_marker(std::string_view text) {
    return text_util::to_ascii_upper(text).find(MARKER_REPLAN) != std::string::npos;
}

bool has_failure_marker(std::string_view text) {
    return contains_failed_marker(text_util::to_ascii_upper(text));
}

bool has_terminal_marker(std::string_view text) {
    std::string upper = text_util::to_ascii_upper(text);
    return upper.find(MARKER_COMPLETE) != std::string::npos ||
           upper.find(MARKER_REPLAN) != std::string::npos ||
           contains_failed_marker(upper);
}

bool starts_with_complete(std::string_view text) {
    if (text.size() < MARKER_COMPLETE.size()) return false;
    return text_util::eq_ignore_ascii_case(text.substr(0, MARKER_COMPLETE.size()), MARKER_COMPLETE);
}

bool has_revocation_marker(std::string_view text) {
    std::string upper = text_util::to_ascii_upper(text);
    if (upper.find(MARKER_COMPLETE) != std::string::npos) return false;
    LineMap map = build_line_map(upper);
    for (const auto& [s, e] : find_all(upper, REVOCATION_TOKEN)) {
        if (placement_of(s, map, upper) == Placement::LineStart && whole_marker_token(upper, e)) {
            return true;
        }
    }
    return false;
}

std::optional<std::string_view> failure_reason(std::string_view text) {
    for (const auto& verdict : FAILURE_VERDICTS) {
        std::size_t pos = text.find(verdict.prefix);
        if (pos == std::string_view::npos) continue;
        std::string_view after = text.substr(pos + verdict.prefix.size());
        std::optional<std::string_view> cand;
        switch (verdict.shape) {
            case ReasonShape::Parenthesis: {
                std::size_t close = after.find(')');
                if (close != std::string_view::npos) {
                    cand = after.substr(0, close);
                }
                break;
            }
            case ReasonShape::ColonLine:
                cand = first_non_empty_line(after);
                break;
            case ReasonShape::OptionalParenThenColonLine: {
                std::string_view s = text_util::trim_start(after);
                if (!s.empty() && s.front() == '(') {
                    std::size_t close = s.find(')');
                    if (close != std::string_view::npos) {
                        s = s.substr(close + 1);
                    }
                }
                if (!s.empty() && s.front() == ':') s.remove_prefix(1);
                cand = first_non_empty_line(s);
                break;
            }
        }
        if (cand.has_value()) {
            std::string_view trimmed = text_util::trim(*cand);
            if (!trimmed.empty()) return trimmed;
        }
    }
    return std::nullopt;
}

bool is_failure_verdict_word(std::string_view value) {
    for (std::string_view w : FAILURE_VERDICT_WORDS) {
        if (text_util::eq_ignore_ascii_case(value, w)) return true;
    }
    return false;
}

bool has_failure_verdict_cue(std::string_view upper) {
    for (std::string_view cue : FAILURE_PROSE_CUES) {
        if (upper.find(cue) != std::string_view::npos) return true;
    }
    return false;
}

bool has_failure_word(std::string_view text) {
    std::string lower = text_util::to_ascii_lower(text);
    for (std::string_view stem : FAILURE_WORD_STEMS) {
        if (lower.find(stem) != std::string::npos) return true;
    }
    return false;
}

std::string revoke_completion(std::string_view text) {
    std::string upper = text_util::to_ascii_upper(text);
    std::string out(text);
    auto matches = find_all(upper, MARKER_COMPLETE);
    for (auto it = matches.rbegin(); it != matches.rend(); ++it) {
        out.replace(it->first, it->second - it->first, REVOCATION_TOKEN);
    }
    return out;
}

} // namespace marmel::markers

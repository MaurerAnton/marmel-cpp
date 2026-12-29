// SPDX-License-Identifier: AGPL-3.0-only
// Verify-before-parse session bundle restore ladder (L0-L9) and 2-pass
// idempotent normalization (N0-N6).
// Rust origin: src/session/restore.rs.

#include "marmel/session/session.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"
#include "marmel/json.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/types.hpp"

namespace marmel::session {

namespace {

constexpr std::uint8_t PASS_SET_RUNS = 2;

struct Loaded {
    SectionKind kind = SectionKind::Manager;
    std::optional<ManagerSection> manager;
    std::optional<UiSection> ui;
    std::optional<WorkerSection> worker;
};

struct SecondPassEvidence {
    std::vector<std::string> extra_pruned_ids;
    bool changed = false;
    std::optional<std::size_t> installed_drift;
};

struct NormalizeInternalResult {
    std::vector<MessageRecord> records;
    NormalizeReport report;
    std::optional<Refusal> refusal;
};

bool starts_with(std::string_view s, std::string_view prefix) noexcept {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool ends_with(std::string_view s, std::string_view suffix) noexcept {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string_view file_stem(std::string_view rel_path) noexcept {
    const std::size_t slash = rel_path.rfind('/');
    std::string_view name = (slash == std::string_view::npos) ? rel_path : rel_path.substr(slash + 1);
    if (ends_with(name, ".json")) {
        name.remove_suffix(5);
    }
    return name;
}

std::string worker_key_from_rel_path(std::string_view rel_path) {
    const std::string_view stem = file_stem(rel_path);
    if (auto decoded = percent_unescape(stem)) {
        return *decoded;
    }
    return std::string(stem);
}

std::string join_strings(const std::vector<std::string>& items, std::string_view sep) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) {
            out.append(sep);
        }
        out.append(items[i]);
    }
    return out;
}

std::optional<std::string> read_file_bytes(const std::filesystem::path& path, std::string& err_out) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        err_out = "cannot open file";
        return std::nullopt;
    }
    std::string bytes;
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0) {
        in.clear();
        in.seekg(0, std::ios::beg);
        char buf[8192];
        while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
            bytes.append(buf, static_cast<std::size_t>(in.gcount()));
        }
        if (in.bad()) {
            err_out = "read failed";
            return std::nullopt;
        }
        return bytes;
    }
    in.seekg(0, std::ios::beg);
    bytes.resize(static_cast<std::size_t>(size));
    if (size > 0) {
        in.read(bytes.data(), size);
        if (!in) {
            err_out = "read failed";
            return std::nullopt;
        }
    }
    return bytes;
}

Refusal classify_json_parse_error(std::string_view member,
                                  const JsonParseError& err,
                                  std::size_t byte_len) {
    const std::string text = err.what();
    const RefusalCode code = (text.find("unknown field") != std::string::npos)
                                 ? RefusalCode::UnknownField
                                 : RefusalCode::Json;
    return Refusal::make(code,
                         std::string(member) + ": " + text + " (0 bytes read: " +
                             std::to_string(byte_len) + " bytes total)",
                         std::string(member));
}

Refusal classify_strict_parse_refusal(std::string_view member,
                                      const Refusal& r,
                                      std::size_t byte_len) {
    std::string msg = r.message;
    if (msg.empty()) {
        msg = std::string(member) + ": parse failed (" + std::to_string(byte_len) + " bytes read)";
    } else if (msg.find(std::string(member)) == std::string::npos) {
        msg = std::string(member) + ": " + msg + " (" + std::to_string(byte_len) + " bytes read)";
    }
    return Refusal::make(r.code, std::move(msg), std::string(member));
}

Refusal make_unstable_refusal(const char* rule,
                              const std::string& detail,
                              const NormalizeReport& report) {
    const std::string msg =
        std::string(rule) + ": " + detail + " — pass 1 applied " +
        std::to_string(report.applied.size()) + " rule(s) over " +
        std::to_string(report.messages_before) + " message(s) (" +
        std::to_string(report.pruned_orphan_ids.size()) + " pruned, " +
        std::to_string(report.synthesized_aborted_ids.size()) + " synthesized, " +
        std::to_string(report.regrouped_ids.size()) + " regrouped, " +
        std::to_string(report.dropped_duplicate_ids.size()) +
        " duplicate(s) dropped) and pass 2 did not leave them alone, so the input admitted two "
        "incompatible readings; the loader refuses: it does not loop to a fixed point, does not "
        "choose a reading, and never persists a normalized copy (A §8.4)";
    return Refusal::make(RefusalCode::NormalizationUnstable, msg, std::string(MANAGER_FILE));
}

// ---------------------------------------------------------------------------
// Position / diff helpers for normalization
// ---------------------------------------------------------------------------

using PositionList = std::vector<std::pair<std::string, std::size_t>>;

PositionList result_positions(const std::vector<types::Message>& wire) {
    PositionList out;
    for (std::size_t i = 0; i < wire.size(); ++i) {
        if (wire[i].role == types::MsgRole::Tool) {
            out.emplace_back(wire[i].tool_call_id, i);
        }
    }
    return out;
}

PositionList tool_result_positions(const std::vector<MessageRecord>& messages) {
    PositionList out;
    for (std::size_t i = 0; i < messages.size(); ++i) {
        if (messages[i].role == MessageRecordRole::Tool) {
            out.emplace_back(messages[i].tool_call_id, i);
        }
    }
    return out;
}

PositionList dropped_results(const PositionList& before, const PositionList& after) {
    PositionList remaining = after;
    PositionList dropped;
    for (const auto& entry : before) {
        auto it = std::find_if(remaining.begin(), remaining.end(),
                               [&](const auto& other) { return other.first == entry.first; });
        if (it != remaining.end()) {
            remaining.erase(it);
        } else {
            dropped.push_back(entry);
        }
    }
    return dropped;
}

PositionList added_results(const PositionList& before, const PositionList& after) {
    PositionList seen = before;
    PositionList added;
    for (const auto& entry : after) {
        auto it = std::find_if(seen.begin(), seen.end(),
                               [&](const auto& other) { return other.first == entry.first; });
        if (it != seen.end()) {
            seen.erase(it);
        } else {
            added.push_back(entry);
        }
    }
    return added;
}

struct MovedEntry {
    std::string id;
    std::size_t before;
    std::size_t after;
};

std::vector<MovedEntry> moved_results(const PositionList& before, const PositionList& after) {
    PositionList pool = after;
    std::vector<MovedEntry> moved;
    for (const auto& entry : before) {
        auto it = std::find_if(pool.begin(), pool.end(),
                               [&](const auto& other) { return other.first == entry.first; });
        if (it != pool.end()) {
            const std::size_t landed = it->second;
            pool.erase(it);
            if (landed != entry.second) {
                moved.push_back(MovedEntry{entry.first, entry.second, landed});
            }
        }
    }
    return moved;
}

std::optional<std::size_t> decode_drift(const std::vector<MessageRecord>& stored,
                                        const std::vector<types::Message>& wire) {
    const std::size_t n = std::min(stored.size(), wire.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (MessageRecord::from_wire(wire[i]) != stored[i]) {
            return i;
        }
    }
    if (stored.size() != wire.size()) {
        return n;
    }
    return std::nullopt;
}

std::optional<std::size_t> first_record_drift(const std::vector<MessageRecord>& before,
                                              const std::vector<MessageRecord>& after) {
    const std::size_t n = std::min(before.size(), after.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (before[i] != after[i]) {
            return i;
        }
    }
    if (before.size() != after.size()) {
        return n;
    }
    return std::nullopt;
}

std::vector<const MessageRecord*> non_tool_turns(const std::vector<MessageRecord>& messages) {
    std::vector<const MessageRecord*> out;
    for (const auto& m : messages) {
        if (m.role != MessageRecordRole::Tool) {
            out.push_back(&m);
        }
    }
    return out;
}

std::vector<const MessageRecord*> pinned_non_tool_turns(const std::vector<MessageRecord>& messages,
                                                        std::size_t window) {
    std::vector<const MessageRecord*> out;
    const std::size_t limit = std::min(window, messages.size());
    for (std::size_t i = 0; i < limit; ++i) {
        if (messages[i].role != MessageRecordRole::Tool) {
            out.push_back(&messages[i]);
        }
    }
    return out;
}

std::optional<std::string> unpaired_message_drift(const std::vector<MessageRecord>& before,
                                                  const std::vector<MessageRecord>& after) {
    const auto before_kept = non_tool_turns(before);
    const auto after_kept = non_tool_turns(after);
    if (before_kept.size() != after_kept.size()) {
        return "the pass set changed the number of non-tool messages " +
               std::to_string(before_kept.size()) + " -> " +
               std::to_string(after_kept.size()) + " (vector " + std::to_string(before.size()) +
               " -> " + std::to_string(after.size()) +
               "); the reused grammar prunes, moves and synthesizes tool results and touches "
               "nothing else (manager/context.rs:441-443)";
    }
    for (std::size_t i = 0; i < before_kept.size(); ++i) {
        if (*before_kept[i] != *after_kept[i]) {
            return "the pass set rewrote or re-ordered non-tool message #" + std::to_string(i) +
                   " (`" + std::string(before_kept[i]->role_str()) + "` -> `" +
                   std::string(after_kept[i]->role_str()) +
                   "`); advisory and checkpoint text is opaque and turns are never re-roled or "
                   "re-ordered (A §4 R-PIN-3/R-PIN-4)";
        }
    }
    return std::nullopt;
}

std::optional<std::string> pinned_identity_drift(const std::vector<MessageRecord>& before,
                                                 const std::vector<MessageRecord>& after,
                                                 std::size_t window) {
    if (before.size() < 2) {
        return std::nullopt;
    }
    if (after.size() < 2) {
        return "the pinned region needs at least the two pinned messages; the pass set left " +
               std::to_string(after.size()) + " message(s) out of " +
               std::to_string(before.size());
    }
    for (std::size_t index = 0; index < 2; ++index) {
        if (!(before[index] == after[index])) {
            return "messages[" + std::to_string(index) +
                   "] is no longer byte-identical after normalization (`" +
                   std::string(before[index].role_str()) + "` -> `" +
                   std::string(after[index].role_str()) + "`): the pinned " +
                   (index == 0 ? "system prompt" : "goal") + " was rewritten by a pass (REQ-CORE-00" +
                   std::to_string(index + 1) + ")";
        }
    }
    if (before[0].role == MessageRecordRole::System &&
        before[1].role == MessageRecordRole::User) {
        if (!(after[0].role == MessageRecordRole::System &&
              after[1].role == MessageRecordRole::User)) {
            return "messages[0]/messages[1] of the installed transcript are `" +
                   std::string(after[0].role_str()) + "`/`" +
                   std::string(after[1].role_str()) +
                   "` but must be system/user (REQ-CORE-001/002)";
        }
    }
    const auto b_turns = pinned_non_tool_turns(before, window);
    const auto a_turns = pinned_non_tool_turns(after, window);
    if (b_turns.size() != a_turns.size()) {
        return "the pinned window [0, " + std::to_string(window) +
               ") lost or rewrote a turn across the pass set";
    }
    for (std::size_t i = 0; i < b_turns.size(); ++i) {
        if (*b_turns[i] != *a_turns[i]) {
            return "the pinned window [0, " + std::to_string(window) +
                   ") lost or rewrote a turn across the pass set";
        }
    }
    return std::nullopt;
}

NormalizeInternalResult run_normalize(std::vector<MessageRecord> messages,
                                      const DanglingToolCallState& recorded,
                                      const PinWitness& pins,
                                      std::size_t pinned_prefix_end,
                                      manager::ContextEngine& engine) {
    NormalizeInternalResult result;
    const std::size_t messages_before = messages.size();
    NormalizeReport& report = result.report;
    report.pinned_prefix_end_before = pinned_prefix_end;
    report.pinned_prefix_end_after = pinned_prefix_end;
    report.messages_before = messages_before;
    report.messages_after = messages_before;

    // N0: decode to wire types and assert decode/re-encode byte identity.
    const std::vector<MessageRecord>& stored = messages;
    const PositionList stored_positions = tool_result_positions(stored);
    std::vector<types::Message> wire;
    wire.reserve(stored.size());
    for (const auto& rec : stored) {
        wire.push_back(rec.into_wire());
    }
    if (auto drift_idx = decode_drift(stored, wire)) {
        result.refusal = make_unstable_refusal(
            "N0/N4",
            "decoding message " + std::to_string(*drift_idx) +
                " and re-encoding it is not the identity: the pass set would have rewritten a "
                "persisted record (`None` vs `Some(\"\")`, `reasoning_content` or verbatim "
                "`arguments`), so the transcript does not have one stable reading",
            report);
        return result;
    }

    // N1: prune orphan tool results first (so reports distinguish orphans from duplicates).
    std::vector<types::Message> pruned =
        manager::prune_orphan_tool_messages(std::move(wire));
    const PositionList after_prune = result_positions(pruned);
    for (const auto& [id, index] : dropped_results(stored_positions, after_prune)) {
        report.pruned_orphan_ids.push_back(id);
        report.applied.push_back(AppliedRule{
            std::string(AppliedRule::N1_PRUNE),
            id,
            index,
            std::nullopt,
        });
    }
    wire = std::move(pruned);

    // N2: repair assistant tool_calls <-> tool results via the engine seam.
    engine.messages_mut().clear();
    for (const auto& msg : wire) {
        engine.append(msg);
    }
    const PositionList pre_repair = result_positions(wire);
    wire.clear();

    const std::vector<types::Message> before_repair = engine.messages();
    std::vector<types::Message> repaired_msgs =
        manager::repair_tool_call_pairs(before_repair);
    const bool repaired = (before_repair != repaired_msgs);
    engine.messages_mut() = std::move(repaired_msgs);
    wire = engine.messages();

    const PositionList healed = result_positions(wire);
    if (repaired) {
        for (const auto& [id, index] : dropped_results(pre_repair, healed)) {
            report.dropped_duplicate_ids.push_back(id);
            report.applied.push_back(AppliedRule{
                std::string(AppliedRule::N2_DEDUPLICATE),
                id,
                index,
                std::nullopt,
            });
        }
        for (const auto& [id, index] : added_results(pre_repair, healed)) {
            report.synthesized_aborted_ids.push_back(id);
            report.applied.push_back(AppliedRule{
                std::string(AppliedRule::N2_SYNTHESIZE),
                id,
                std::nullopt,
                index,
            });
        }
    }
    for (const auto& moved : moved_results(stored_positions, healed)) {
        report.regrouped_ids.push_back(moved.id);
        report.applied.push_back(AppliedRule{
            std::string(AppliedRule::N2_REGROUP),
            moved.id,
            moved.before,
            moved.after,
        });
    }
    report.passes = 1;
    report.messages_after = wire.size();

    // N3 + N4: materialize records and assert pin identity + tool-only drift.
    std::vector<MessageRecord> records;
    records.reserve(wire.size());
    for (const auto& msg : wire) {
        records.push_back(MessageRecord::from_wire(msg));
    }

    const PinWitness pins_after = witness_of(records).value_or(PinWitness{0, 0});
    if (pins_after != pins) {
        result.refusal = Refusal::make(
            RefusalCode::PinViolation,
            "N3: normalization changed a pinned message — witness is now system " +
                std::to_string(pins_after.system_prompt_len) + " bytes / goal " +
                std::to_string(pins_after.goal_len) + " bytes, recorded system " +
                std::to_string(pins.system_prompt_len) + " / goal " +
                std::to_string(pins.goal_len),
            std::string(MANAGER_FILE));
        return result;
    }
    const std::size_t window_after = pinned_prefix_end_records(records);
    report.pinned_prefix_end_after = window_after;
    if (window_after != pinned_prefix_end) {
        result.refusal = Refusal::make(
            RefusalCode::PinViolation,
            "N3: a normalization pass moved the pinned window: " +
                std::to_string(pinned_prefix_end) + " -> " + std::to_string(window_after) +
                " (pinned_prefix_end_expected " + std::to_string(pinned_prefix_end) +
                ", pinned_prefix_end_actual " + std::to_string(window_after) +
                "; A §8.2: there is no 'the repair moved the window, accept it' branch)",
            std::string(MANAGER_FILE));
        return result;
    }
    if (auto pin_drift = pinned_identity_drift(stored, records, pinned_prefix_end)) {
        result.refusal = Refusal::make(RefusalCode::PinViolation, "N3: " + *pin_drift,
                                       std::string(MANAGER_FILE));
        return result;
    }
    if (auto msg_drift = unpaired_message_drift(stored, records)) {
        result.refusal = make_unstable_refusal("N4", *msg_drift, report);
        return result;
    }

    // N5: run N1+N2 a second time; must be a no-op.
    std::vector<types::Message> second_wire;
    second_wire.reserve(records.size());
    for (const auto& rec : records) {
        second_wire.push_back(rec.into_wire());
    }
    const PositionList second_before = result_positions(second_wire);
    second_wire = manager::prune_orphan_tool_messages(std::move(second_wire));
    const PositionList extra_pruned = dropped_results(second_before, result_positions(second_wire));

    engine.messages_mut().clear();
    for (const auto& msg : second_wire) {
        engine.append(msg);
    }
    const std::vector<types::Message> second_before_repair = engine.messages();
    std::vector<types::Message> second_repaired =
        manager::repair_tool_call_pairs(second_before_repair);
    const bool second_changed = (second_before_repair != second_repaired);
    engine.messages_mut() = std::move(second_repaired);

    std::vector<MessageRecord> second_records;
    second_records.reserve(engine.messages().size());
    for (const auto& msg : engine.messages()) {
        second_records.push_back(MessageRecord::from_wire(msg));
    }

    SecondPassEvidence evidence;
    for (const auto& [id, _] : extra_pruned) {
        evidence.extra_pruned_ids.push_back(id);
    }
    evidence.changed = second_changed;
    evidence.installed_drift = first_record_drift(records, second_records);

    std::vector<std::string> findings;
    if (!evidence.extra_pruned_ids.empty()) {
        findings.push_back(
            "the second N1 pass pruned " +
            std::to_string(evidence.extra_pruned_ids.size()) + " more tool result(s): " +
            join_strings(evidence.extra_pruned_ids, ","));
    }
    if (evidence.changed) {
        findings.push_back(
            "the second `ensure_tool_call_pairs` pass changed the transcript, breaking the "
            "idempotence that pass is documented with (manager/context.rs:887-890)");
    }
    if (evidence.installed_drift.has_value()) {
        findings.push_back(
            "the installed vector and the re-passed vector differ at message " +
            std::to_string(*evidence.installed_drift));
    }
    if (!findings.empty()) {
        result.refusal = make_unstable_refusal("N5", join_strings(findings, "; "), report);
        return result;
    }

    report.passes = PASS_SET_RUNS;
    report.stable = true;

    // N6: witness consistency check against synthesized ids.
    if (recorded.kind == DanglingStateKind::Healed) {
        for (const auto& id : report.synthesized_aborted_ids) {
            if (std::find(recorded.aborted_tool_call_ids.begin(),
                          recorded.aborted_tool_call_ids.end(),
                          id) != recorded.aborted_tool_call_ids.end()) {
                report.n6_disagreements.push_back(
                    "N6: the recorded witness claims tool_call_id " + id +
                    " was already healed with " + std::string(ABORTED_TOOL_RESULT) +
                    ", yet N2 found no result for it and synthesized one again — witness and "
                    "transcript disagree; reported, not reconciled");
            }
        }
    }

    result.records = std::move(records);
    return result;
}

// ---------------------------------------------------------------------------
// Restore ladder helpers
// ---------------------------------------------------------------------------

std::vector<std::string> orphan_members(const std::filesystem::path& bundle,
                                        const std::set<std::string>& listed) {
    std::vector<std::string> orphans;

    auto scan = [&](const std::filesystem::path& dir, std::string_view prefix) {
        std::error_code ec;
        if (!std::filesystem::exists(dir, ec) || ec) {
            return;
        }
        std::filesystem::directory_iterator it(dir, ec);
        if (ec) {
            return;
        }
        const std::filesystem::directory_iterator end;
        for (; it != end; it.increment(ec)) {
            if (ec) {
                break;
            }
            const std::string name = it->path().filename().string();
            if (!name.empty() && name[0] == '.') {
                continue;
            }
            if (!ends_with(name, ".json")) {
                continue;
            }
            std::string rel;
            if (prefix.empty()) {
                rel = name;
            } else {
                rel.assign(prefix);
                rel += name;
            }
            if (rel == MANIFEST_FILE) {
                continue;
            }
            if (listed.find(rel) == listed.end()) {
                orphans.push_back(std::move(rel));
            }
        }
    };

    scan(bundle, "");
    scan(bundle / std::string(WORKERS_DIR_NAME), std::string(WORKERS_DIR_NAME) + "/");
    std::sort(orphans.begin(), orphans.end());
    return orphans;
}

RestoreOutcome make_no_bundle(const std::filesystem::path& bundle) {
    RestoreOutcome out;
    out.kind = RestoreOutcomeKind::NoBundle;
    out.bundle = bundle;
    if (bundle.has_parent_path()) {
        const std::filesystem::path parent = bundle.parent_path();
        for (std::string_view name : {LEGACY_TRANSCRIPT_FILE, LEGACY_UI_TRANSCRIPT_FILE}) {
            const std::filesystem::path p = parent / std::string(name);
            std::error_code ec;
            if (std::filesystem::is_regular_file(p, ec) && !ec) {
                out.legacy_journals.push_back(p);
            }
        }
    }
    out.orphan_members = orphan_members(bundle, {});
    return out;
}

std::optional<Refusal> check_header(const SectionHeader& header,
                                    const ManifestMember& member,
                                    const Manifest& manifest,
                                    std::string_view rel_path) {
    std::vector<std::string> disagreements;
    if (header.format_version != manifest.format_version) {
        disagreements.push_back("format_version " + std::to_string(header.format_version) +
                                " vs manifest " + std::to_string(manifest.format_version));
    }
    if (header.schema_version != manifest.schema_version) {
        disagreements.push_back("schema_version " + std::to_string(header.schema_version) +
                                " vs manifest " + std::to_string(manifest.schema_version));
    }
    if (header.session_id != manifest.session_id) {
        disagreements.push_back("session_id \"" + header.session_id + "\" vs manifest \"" +
                                manifest.session_id + "\"");
    }
    if (header.kind != member.kind) {
        disagreements.push_back("kind mismatch vs manifest");
    }
    if (header.saved_wall != member.saved_wall) {
        disagreements.push_back("saved_wall " + header.saved_wall + " vs manifest " +
                                member.saved_wall);
    }
    if (std::bit_cast<std::uint64_t>(header.saved_elapsed_secs) !=
        std::bit_cast<std::uint64_t>(member.saved_elapsed_secs)) {
        disagreements.push_back("saved_elapsed_secs " +
                                std::to_string(header.saved_elapsed_secs) + " vs manifest " +
                                std::to_string(member.saved_elapsed_secs));
    }
    if (header.member_count != 1 || header.member_index != 0) {
        disagreements.push_back("member_count/member_index " +
                                std::to_string(header.member_count) + "/" +
                                std::to_string(header.member_index) +
                                " vs the one-member-per-file rule 1/0");
    }
    if (disagreements.empty()) {
        return std::nullopt;
    }
    return Refusal::make(RefusalCode::HeaderManifestDisagreement,
                         std::string(rel_path) + " disagrees with " +
                             std::string(MANIFEST_FILE) + ": " +
                             join_strings(disagreements, "; "),
                         std::string(rel_path));
}

struct LoadMemberResult {
    std::optional<Loaded> loaded;
    std::optional<Refusal> refusal;
};

LoadMemberResult load_member(const std::filesystem::path& bundle,
                             const ManifestMember& member,
                             const Manifest& manifest) {
    LoadMemberResult out;
    const std::filesystem::path path = bundle / member.rel_path;

    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        out.refusal = Refusal::make(
            RefusalCode::MissingMember,
            member.rel_path + " is listed by " + std::string(MANIFEST_FILE) +
                " but is absent on disk (manifest says " + std::to_string(member.byte_len) +
                " bytes, fingerprint " + [&] {
                    char buf[32];
                    std::snprintf(buf, sizeof(buf), "0x%016llx",
                                  static_cast<unsigned long long>(member.fingerprint));
                    return std::string(buf);
                }() + ")",
            member.rel_path);
        return out;
    }

    std::string read_err;
    auto bytes_opt = read_file_bytes(path, read_err);
    if (!bytes_opt.has_value()) {
        out.refusal = Refusal::make(
            RefusalCode::Io,
            "cannot read " + path.string() + ": " + read_err,
            member.rel_path);
        return out;
    }
    const std::string& bytes = *bytes_opt;

    // L4: byte_len then FNV-1a fingerprint.
    if (static_cast<std::uint64_t>(bytes.size()) != member.byte_len) {
        out.refusal = Refusal::make(
            RefusalCode::ByteLen,
            member.rel_path + ": manifest says " + std::to_string(member.byte_len) +
                " bytes, the file on disk is " + std::to_string(bytes.size()) + " bytes",
            member.rel_path);
        return out;
    }
    const std::uint64_t actual = fingerprint(bytes);
    if (actual != member.fingerprint) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "0x%016llx != 0x%016llx",
                      static_cast<unsigned long long>(member.fingerprint),
                      static_cast<unsigned long long>(actual));
        out.refusal = Refusal::make(
            RefusalCode::Fingerprint,
            member.rel_path + ": fingerprint " + std::string(buf) + " (" +
                std::to_string(bytes.size()) + " bytes on both sides)",
            member.rel_path);
        return out;
    }

    // L5: JSON parse, strict schema decode, header cross-check.
    std::string parse_err;
    auto json_opt = Json::try_parse(bytes, &parse_err);
    if (!json_opt.has_value()) {
        out.refusal = classify_json_parse_error(member.rel_path,
                                                JsonParseError(parse_err.empty() ? "invalid JSON"
                                                                                 : parse_err),
                                                bytes.size());
        return out;
    }

    Refusal strict_refusal;
    switch (member.kind) {
        case SectionKind::Manager: {
            auto file = manager_file_from_json_strict(*json_opt, member.rel_path, &strict_refusal);
            if (!file.has_value()) {
                out.refusal = classify_strict_parse_refusal(member.rel_path, strict_refusal,
                                                            bytes.size());
                return out;
            }
            if (auto hdr_err = check_header(file->header, member, manifest, member.rel_path)) {
                out.refusal = std::move(*hdr_err);
                return out;
            }
            Loaded l;
            l.kind = SectionKind::Manager;
            l.manager = std::move(file->section);
            out.loaded = std::move(l);
            return out;
        }
        case SectionKind::Ui: {
            auto file = ui_file_from_json_strict(*json_opt, member.rel_path, &strict_refusal);
            if (!file.has_value()) {
                out.refusal = classify_strict_parse_refusal(member.rel_path, strict_refusal,
                                                            bytes.size());
                return out;
            }
            if (auto hdr_err = check_header(file->header, member, manifest, member.rel_path)) {
                out.refusal = std::move(*hdr_err);
                return out;
            }
            Loaded l;
            l.kind = SectionKind::Ui;
            l.ui = std::move(file->section);
            out.loaded = std::move(l);
            return out;
        }
        case SectionKind::Worker: {
            auto file = worker_file_from_json_strict(*json_opt, member.rel_path, &strict_refusal);
            if (!file.has_value()) {
                out.refusal = classify_strict_parse_refusal(member.rel_path, strict_refusal,
                                                            bytes.size());
                return out;
            }
            if (auto hdr_err = check_header(file->header, member, manifest, member.rel_path)) {
                out.refusal = std::move(*hdr_err);
                return out;
            }
            const std::string_view stem = file_stem(member.rel_path);
            Refusal unescape_refusal;
            auto decoded_opt = percent_unescape(stem, &unescape_refusal);
            if (!decoded_opt.has_value()) {
                out.refusal = classify_strict_parse_refusal(member.rel_path, unescape_refusal,
                                                            bytes.size());
                return out;
            }
            const std::string& decoded = *decoded_opt;
            if (decoded != file->section.worker_key) {
                out.refusal = Refusal::make(
                    RefusalCode::MissingMember,
                    member.rel_path + " decodes to worker key \"" + decoded +
                        "\" but the section inside it says \"" + file->section.worker_key +
                        "\": the path is the authority, the file is not a member of this worker",
                    member.rel_path);
                return out;
            }
            Loaded l;
            l.kind = SectionKind::Worker;
            l.worker = std::move(file->section);
            out.loaded = std::move(l);
            return out;
        }
    }
    out.refusal = Refusal::make(RefusalCode::Json, "unknown section kind", member.rel_path);
    return out;
}

std::optional<Refusal> structural_violation(const ManagerSection& manager,
                                            const UiSection& ui,
                                            const std::vector<WorkerSection>& workers,
                                            const Manifest& manifest) {
    if (manager.messages.size() < 2) {
        return Refusal::make(
            RefusalCode::PinViolation,
            "L7: manager.json holds " + std::to_string(manager.messages.size()) +
                " messages, fewer than the two pinned messages",
            std::string(MANAGER_FILE));
    }

    for (const auto& worker : workers) {
        auto check_point = [&](const char* field, const TimePoint& point)
            -> std::optional<Refusal> {
            if (!point.is_sane()) {
                return Refusal::make(
                    RefusalCode::HeaderManifestDisagreement,
                    "L7 (§5.6): worker " + worker.worker_key + " " + field + " is " +
                        std::to_string(point.elapsed_secs) +
                        " s — negative, NaN or infinite monotonic offsets are refused, never "
                        "defaulted to now",
                    worker_rel_path(worker.worker_key));
            }
            return std::nullopt;
        };
        if (auto r = check_point("started", worker.started)) {
            return r;
        }
        if (worker.completed.has_value()) {
            if (auto r = check_point("completed", *worker.completed)) {
                return r;
            }
        }
        if (worker.last_activity.has_value()) {
            if (auto r = check_point("last_activity", *worker.last_activity)) {
                return r;
            }
        }
    }

    const auto ui_violations = ui.structural_violations();
    if (!ui_violations.empty()) {
        return Refusal::make(
            RefusalCode::HeaderManifestDisagreement,
            "L7 (§6.5): ui.json: " + join_strings(ui_violations, "; "),
            std::string(UI_FILE));
    }

    const auto floor_violations =
        identity_floors_sanity_violations(manifest.identity_floors, workers);
    if (!floor_violations.empty()) {
        return Refusal::make(
            RefusalCode::HeaderManifestDisagreement,
            "L7 (§5.7): " + join_strings(floor_violations, "; "),
            std::string(MANIFEST_FILE));
    }

    return std::nullopt;
}

std::string describe_dangling(const DanglingToolCallState& state) {
    switch (state.kind) {
        case DanglingStateKind::Balanced:
            return "balanced";
        case DanglingStateKind::Dangling: {
            std::vector<std::string> ids;
            ids.reserve(state.calls.size());
            for (const auto& c : state.calls) {
                ids.push_back(c.tool_call_id);
            }
            return "dangling " + std::to_string(state.calls.size()) + " call(s): " +
                   join_strings(ids, ",");
        }
        case DanglingStateKind::OrphanedResults:
            return "orphaned results " + join_strings(state.tool_call_ids, ",");
        case DanglingStateKind::Healed:
            return "healed " + join_strings(state.aborted_tool_call_ids, ",");
    }
    return "balanced";
}

void n6_witness_warnings(RepairReport& report,
                         const ManagerSection& normalized,
                         const ManagerSection& stored,
                         const std::vector<WorkerSection>& workers) {
    const DanglingToolCallState observed = DanglingToolCallState::observe(normalized.messages);
    if (observed != stored.dangling) {
        report.warnings.push_back(
            "manager.json recorded dangling state " + describe_dangling(stored.dangling) +
            " but N1/N2 left " + describe_dangling(observed) + ": " +
            std::to_string(report.orphan_tool_results_pruned +
                           report.aborted_results_synthesized + report.tool_results_regrouped) +
            " rule(s) applied, reported not reconciled");
    }
    if (normalized.pinned_prefix_end != stored.pinned_prefix_end) {
        report.warnings.push_back("manager.json pinned_prefix_end " +
                                  std::to_string(stored.pinned_prefix_end) + " -> " +
                                  std::to_string(normalized.pinned_prefix_end) +
                                  " after normalization");
    }
    for (const auto& worker : workers) {
        if (worker.status == WorkerStatus::Unrecoverable) {
            continue;
        }
        const DanglingToolCallState w_observed = DanglingToolCallState::observe(worker.history);
        if (w_observed != worker.dangling) {
            report.warnings.push_back("worker " + worker.worker_key + " recorded dangling state " +
                                      describe_dangling(worker.dangling) + " but N1/N2 left " +
                                      describe_dangling(w_observed));
        }
    }
}

agents::Agent role_hint_from_key(std::string_view key) {
    std::size_t end = key.find_first_of("-/#");
    const std::string_view head =
        (end == std::string_view::npos) ? key : key.substr(0, end);
    return agents::agent_from_str(head).value_or(agents::Agent::Generalist);
}

std::optional<std::string> task_hint_from_key(std::string_view key) {
    const std::size_t end = key.find_first_of("-/#");
    const std::string_view head = (end == std::string_view::npos) ? key : key.substr(0, end);
    if (key.size() <= head.size() || key[head.size()] != '-') {
        return std::nullopt;
    }
    const std::string_view rest = key.substr(head.size() + 1);
    if (rest.empty()) {
        return std::nullopt;
    }
    if (rest[0] == 'w') {
        bool all_digits = true;
        for (std::size_t i = 1; i < rest.size(); ++i) {
            if (rest[i] < '0' || rest[i] > '9') {
                all_digits = false;
                break;
            }
        }
        if (all_digits) {
            return std::nullopt;
        }
    }
    return std::string(rest);
}

WorkerSection unrecoverable_worker(const std::string& key, const Refusal& refusal) {
    WorkerSection w;
    w.worker_key = key;
    w.worker_id_seq_value = 0;
    w.role = role_hint_from_key(key);
    w.task_id = task_hint_from_key(key);
    w.status = WorkerStatus::Unrecoverable;
    w.status_label = "unrecoverable";
    w.started = TimePoint::now();
    w.completed = std::nullopt;
    w.last_activity = std::nullopt;
    w.worked_secs = 0.0;
    w.completed_seq = std::nullopt;
    w.context_tokens = 0;
    w.last_tokens = 0;
    w.brief.clear();
    w.history.clear();
    w.history_source = HistorySource::NotCaptured;
    w.dangling = DanglingToolCallState::balanced();
    w.unrecoverable_reason = refusal.message;
    w.non_restorable.push_back(NonRestorableNotice{
        NonRestorableKind::WorkerHistory,
        key,
        refusal.message,
    });
    return w;
}

std::vector<std::string> applied_rules_for(const NormalizeReport& report) {
    std::vector<std::string> rules;
    if (!report.pruned_orphan_ids.empty()) {
        rules.push_back(
            "N1 pruned " + std::to_string(report.pruned_orphan_ids.size()) +
            " orphan tool result(s): " + join_strings(report.pruned_orphan_ids, ","));
    }
    if (!report.synthesized_aborted_ids.empty()) {
        rules.push_back(
            "N2 synthesized " + std::to_string(report.synthesized_aborted_ids.size()) + " " +
            std::string(ABORTED_TOOL_RESULT) + " tool result(s): " +
            join_strings(report.synthesized_aborted_ids, ","));
    }
    if (!report.regrouped_ids.empty()) {
        rules.push_back("N2 regrouped " + std::to_string(report.regrouped_ids.size()) +
                        " tool result(s): " + join_strings(report.regrouped_ids, ","));
    }
    if (!report.dropped_duplicate_ids.empty()) {
        rules.push_back("N2 dropped " + std::to_string(report.dropped_duplicate_ids.size()) +
                        " duplicate tool result(s): " +
                        join_strings(report.dropped_duplicate_ids, ","));
    }
    return rules;
}

std::pair<std::string, std::string> call_of(const std::vector<MessageRecord>& records,
                                            std::string_view id) {
    for (const auto& record : records) {
        if (record.role == MessageRecordRole::Assistant) {
            for (const auto& call : record.tool_calls) {
                if (call.id == id) {
                    return {call.function.name, call.function.arguments};
                }
            }
        }
    }
    return {"<unknown>", "<unknown>"};
}

std::string index_str(const std::optional<std::size_t>& value) {
    return value.has_value() ? std::to_string(*value) : "-";
}

std::string rule_sentence(const AppliedRule& rule,
                          std::string_view subject,
                          const std::vector<MessageRecord>& healed) {
    if (rule.rule == AppliedRule::N1_PRUNE) {
        return "pruned orphan tool result " + rule.tool_call_id + " at message index " +
               index_str(rule.index_before) + " (" + std::string(subject) + ")";
    }
    if (rule.rule == AppliedRule::N2_DEDUPLICATE) {
        return "dropped duplicate tool result " + rule.tool_call_id + " at message index " +
               index_str(rule.index_before) + " (kept the first) (" + std::string(subject) + ")";
    }
    if (rule.rule == AppliedRule::N2_REGROUP) {
        return "regrouped tool result " + rule.tool_call_id + " from message index " +
               index_str(rule.index_before) + " to " + index_str(rule.index_after) + " (" +
               std::string(subject) + ")";
    }
    const auto [function, arguments] = call_of(healed, rule.tool_call_id);
    return "synthesized " + std::string(ABORTED_TOOL_RESULT) + " for tool_call_id " +
           rule.tool_call_id + " (function " + function + ", " + std::string(subject) +
           "): arguments " + arguments;
}

std::string repair_sentence(std::string_view member, const NormalizeReport& norm) {
    return "tool-call pairing repaired (on session restore): missing tool results synthesized as `" +
           std::string(ABORTED_TOOL_RESULT) + "` — " + std::string(member) + ": pruned " +
           std::to_string(norm.pruned_orphan_ids.size()) + " orphan result(s), synthesized " +
           std::to_string(norm.synthesized_aborted_ids.size()) + " placeholder(s), regrouped " +
           std::to_string(norm.regrouped_ids.size()) + ", dropped " +
           std::to_string(norm.dropped_duplicate_ids.size()) + " duplicate(s); history " +
           std::to_string(norm.messages_before) + " -> " + std::to_string(norm.messages_after) +
           " message(s); the bundle was NOT rewritten, the next commit writes the normalized "
           "vector";
}

void announce_repairs(std::string_view member,
                      std::string_view subject,
                      const NormalizeReport& norm,
                      const std::vector<MessageRecord>& healed) {
    if (norm.applied.empty()) {
        return;
    }
    async::log_warn("session::restore", repair_sentence(member, norm));
    for (const auto& rule : norm.applied) {
        if (rule.rule == AppliedRule::N2_REGROUP) {
            async::log_debug("session::restore", rule_sentence(rule, subject, healed));
        } else {
            async::log_warn("session::restore", rule_sentence(rule, subject, healed));
        }
    }
}

NonRestorableNotice dispatched_notice(std::string_view member,
                                      const std::vector<const DanglingCall*>& calls) {
    std::vector<std::string> items;
    items.reserve(calls.size());
    for (const DanglingCall* call : calls) {
        items.push_back("tool_call_id " + call->tool_call_id + " (function " +
                        call->function_name + ", arguments " + call->arguments + ")");
    }
    const std::string list = join_strings(items, "; ");
    return NonRestorableNotice{
        NonRestorableKind::PtyProcess,
        std::string(member),
        list +
            " had already been dispatched when the process died and its result never landed, "
            "so the tool may have run and changed the workspace while its output is gone. The "
            "loader will not re-run it and will not assume the effect did not happen: check "
            "the workspace if these calls mutated it.",
    };
}

void dispatched_dangling(RepairReport& report,
                         std::string_view subject,
                         const DanglingToolCallState& recorded) {
    if (recorded.kind != DanglingStateKind::Dangling) {
        return;
    }
    std::vector<const DanglingCall*> dispatched;
    for (const auto& call : recorded.calls) {
        if (call.dispatched) {
            dispatched.push_back(&call);
        }
    }
    if (dispatched.empty()) {
        return;
    }
    for (const DanglingCall* call : dispatched) {
        report.warnings.push_back(
            "tool_call_id " + call->tool_call_id + " (function " + call->function_name +
            ") was dispatched but never answered: its result is gone and the loader will not "
            "re-run it (" + std::string(subject) + ")");
    }
    NonRestorableNotice notice = dispatched_notice(subject, dispatched);
    bool exists = false;
    for (const auto& existing : report.notices) {
        if (existing.kind == notice.kind && existing.subject == notice.subject) {
            exists = true;
            break;
        }
    }
    if (!exists) {
        report.notices.push_back(std::move(notice));
    }
}

void fold_pass_set(RepairReport& report,
                   std::string_view member,
                   std::string_view subject,
                   const NormalizeReport& norm,
                   const std::vector<MessageRecord>& healed,
                   const std::optional<std::string>& worker_key) {
    report.orphan_tool_results_pruned += norm.pruned_orphan_ids.size();
    report.aborted_results_synthesized += norm.synthesized_aborted_ids.size();
    report.tool_results_regrouped += norm.regrouped_ids.size();
    if (report.normalization_passes == 0) {
        report.normalization_passes = norm.passes;
        report.normalization_stable = norm.stable;
    } else {
        report.normalization_passes = std::max<std::uint8_t>(report.normalization_passes, norm.passes);
        report.normalization_stable = report.normalization_stable && norm.stable;
    }
    for (const auto& disagreement : norm.n6_disagreements) {
        report.warnings.push_back(disagreement);
    }
    for (const auto& rule : norm.applied) {
        report.warnings.push_back(rule_sentence(rule, subject, healed));
    }
    if (worker_key.has_value()) {
        report.worker_counts.push_back(WorkerRepairCounts{
            *worker_key,
            norm.messages_before,
            norm.messages_after,
            applied_rules_for(norm),
        });
        report.warnings.push_back("worker " + *worker_key + ": history " +
                                  std::to_string(norm.messages_before) + " -> " +
                                  std::to_string(norm.messages_after));
    }
    announce_repairs(member, subject, norm, healed);
}

void announce_verdict(const RepairReport& report, const std::filesystem::path& bundle) {
    const std::size_t changed = report.orphan_tool_results_pruned +
                                report.aborted_results_synthesized +
                                report.tool_results_regrouped;
    if (changed > 0) {
        async::log_warn(
            "session::restore",
            "tool-call pairing repaired (on session restore): missing tool results synthesized as `" +
                std::string(ABORTED_TOOL_RESULT) + "` — bundle " + bundle.string() +
                ": manager history " + std::to_string(report.manager_messages_before) + " -> " +
                std::to_string(report.manager_messages_after) + " message(s), worker transcript(s) "
                "normalized " + std::to_string(report.worker_counts.size()) + ", pruned " +
                std::to_string(report.orphan_tool_results_pruned) + " orphan result(s), synthesized " +
                std::to_string(report.aborted_results_synthesized) + " placeholder(s), regrouped " +
                std::to_string(report.tool_results_regrouped) + " result(s), passes " +
                std::to_string(report.normalization_passes) + ", stable " +
                (report.normalization_stable ? "true" : "false") +
                "; the bundle was NOT rewritten, the next commit writes the normalized vector");
    }
    for (const auto& notice : report.notices) {
        std::string kind_label = "Other";
        switch (notice.kind) {
            case NonRestorableKind::CancellationToken: kind_label = "CancellationToken"; break;
            case NonRestorableKind::JoinHandle: kind_label = "JoinHandle"; break;
            case NonRestorableKind::PtyProcess: kind_label = "PtyProcess"; break;
            case NonRestorableKind::DropGuard: kind_label = "DropGuard"; break;
            case NonRestorableKind::PendingNotice: kind_label = "PendingNotice"; break;
            case NonRestorableKind::HarnessStats: kind_label = "HarnessStats"; break;
            case NonRestorableKind::ToolSchemaCharge: kind_label = "ToolSchemaCharge"; break;
            case NonRestorableKind::WorkerHistory: kind_label = "WorkerHistory"; break;
            case NonRestorableKind::Other: kind_label = "Other"; break;
        }
        async::log_warn("session::restore",
                        "not restorable after restore [" + kind_label + "] " + notice.subject +
                            ": " + notice.detail);
    }
    if (!report.workers_unrecoverable.empty()) {
        async::log_warn(
            "session::restore",
            "session restore partially restored " + bundle.string() +
                ": worker history is gone for " +
                join_strings(report.workers_unrecoverable, ", ") + " — the bundle was NOT modified");
    } else if (changed == 0) {
        async::log_info(
            "session::restore",
            "session restore: " + bundle.string() + " normalized cleanly (passes " +
                std::to_string(report.normalization_passes) + ", pins verified " +
                (report.pins_verified ? "true" : "false") + ", " +
                std::to_string(report.workers_restored) +
                " worker(s)); no tool-call pairing repair was needed");
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Public restore API
// ---------------------------------------------------------------------------

std::size_t pinned_prefix_end_records(const std::vector<MessageRecord>& messages) noexcept {
    const std::string_view prefix = manager::REBIRTH_CHECKPOINT_PREFIX;
    for (std::size_t i = messages.size(); i > 2; --i) {
        const std::size_t idx = i - 1;
        const auto& m = messages[idx];
        if (m.role == MessageRecordRole::System || m.role == MessageRecordRole::User) {
            if (m.content.has_value() && starts_with(*m.content, prefix)) {
                return idx + 1;
            }
        }
    }
    return 2;
}

ProcessEnding derive_ending(const ProcessEnding& ending) {
    if (ending.kind == ProcessEndingKind::InProgress) {
        return ProcessEnding::hard_kill_inferred();
    }
    return ending;
}

std::optional<Refusal> verify_pins(const ManagerSection& section, PinStage on) {
    const std::string_view stage = pin_stage_label(on);

    if (section.messages.size() < 2) {
        return Refusal::make(
            RefusalCode::PinViolation,
            "step 1: a " + std::string(stage) +
                " transcript must hold at least the two pinned messages, it holds " +
                std::to_string(section.messages.size()),
            std::string(MANAGER_FILE));
    }

    if (section.messages[0].role != MessageRecordRole::System) {
        return Refusal::make(
            RefusalCode::PinViolation,
            "step 2: messages[0] of a " + std::string(stage) +
                " transcript must be the system prompt (REQ-CORE-001), it is a `" +
                std::string(section.messages[0].role_str()) + "` turn",
            std::string(MANAGER_FILE));
    }
    const std::uint32_t system_prompt_len =
        section.messages[0].content.has_value()
            ? static_cast<std::uint32_t>(section.messages[0].content->size())
            : 0u;

    if (section.messages[1].role != MessageRecordRole::User) {
        return Refusal::make(
            RefusalCode::PinViolation,
            "step 3: messages[1] of a " + std::string(stage) +
                " transcript must be the pinned goal (REQ-CORE-002), it is a `" +
                std::string(section.messages[1].role_str()) + "` turn",
            std::string(MANAGER_FILE));
    }
    const std::uint32_t goal_len =
        section.messages[1].content.has_value()
            ? static_cast<std::uint32_t>(section.messages[1].content->size())
            : 0u;

    const PinWitness witness{system_prompt_len, goal_len};
    if (!(witness == section.pin_witness)) {
        return Refusal::make(
            RefusalCode::PinViolation,
            "step 5: pin witness mismatch on a " + std::string(stage) +
                " transcript — stored system prompt " + std::to_string(witness.system_prompt_len) +
                " bytes vs recorded " + std::to_string(section.pin_witness.system_prompt_len) +
                ", stored goal " + std::to_string(witness.goal_len) + " bytes vs recorded " +
                std::to_string(section.pin_witness.goal_len),
            std::string(MANAGER_FILE));
    }

    const std::size_t recomputed = pinned_prefix_end_records(section.messages);
    if (recomputed != static_cast<std::size_t>(section.pinned_prefix_end)) {
        return Refusal::make(
            RefusalCode::PinViolation,
            "step 4: pinned_prefix_end recomputed as " + std::to_string(recomputed) + " on a " +
                std::string(stage) + " transcript but the section records " +
                std::to_string(section.pinned_prefix_end),
            std::string(MANAGER_FILE));
    }
    return std::nullopt;
}

NormalizeReport normalize(std::vector<MessageRecord>& messages,
                          const DanglingToolCallState& recorded_dangling) {
    const PinWitness pins = witness_of(messages).value_or(PinWitness{0, 0});
    const std::size_t pinned_before = pinned_prefix_end_records(messages);
    manager::ContextEngine scratch(1024);
    NormalizeInternalResult res =
        run_normalize(messages, recorded_dangling, pins, pinned_before, scratch);
    if (res.refusal.has_value()) {
        res.report.stable = false;
        return res.report;
    }
    messages = std::move(res.records);
    return res.report;
}

RestoreOutcome load_bundle(const std::filesystem::path& bundle) {
    auto make_refused = [&](const Refusal& refusal, RepairReport&& report) -> RestoreOutcome {
        async::log_warn("session::restore", refusal.display(bundle));
        RestoreOutcome out;
        out.kind = RestoreOutcomeKind::Refused;
        out.bundle = bundle;
        out.refusal = refusal;
        out.report = std::move(report);
        return out;
    };

    RepairReport empty_report;

    // ---------------------------------------------------------------- L0
    const std::filesystem::path manifest_file = manifest_path(bundle);
    {
        std::error_code ec1, ec2;
        if (!std::filesystem::is_directory(bundle, ec1) ||
            !std::filesystem::is_regular_file(manifest_file, ec2)) {
            return make_no_bundle(bundle);
        }
    }

    // ---------------------------------------------------------------- L1
    std::string read_err;
    auto manifest_bytes_opt = read_file_bytes(manifest_file, read_err);
    if (!manifest_bytes_opt.has_value()) {
        return make_refused(
            Refusal::make(RefusalCode::Io,
                          "cannot read " + manifest_file.string() + ": " + read_err,
                          std::string(MANIFEST_FILE)),
            std::move(empty_report));
    }
    const std::string& manifest_bytes = *manifest_bytes_opt;

    // ---------------------------------------------------------------- L2
    std::string parse_err;
    auto manifest_json_opt = Json::try_parse(manifest_bytes, &parse_err);
    if (!manifest_json_opt.has_value()) {
        return make_refused(
            classify_json_parse_error(MANIFEST_FILE,
                                      JsonParseError(parse_err.empty() ? "invalid JSON" : parse_err),
                                      manifest_bytes.size()),
            std::move(empty_report));
    }
    Refusal manifest_strict_refusal;
    auto manifest_opt = manifest_from_json_strict(*manifest_json_opt, &manifest_strict_refusal);
    if (!manifest_opt.has_value()) {
        return make_refused(
            classify_strict_parse_refusal(MANIFEST_FILE, manifest_strict_refusal,
                                          manifest_bytes.size()),
            std::move(empty_report));
    }
    const Manifest& manifest = *manifest_opt;

    // ---------------------------------------------------------------- L3
    if (manifest.format_version != FORMAT_VERSION) {
        return make_refused(
            Refusal::make(
                RefusalCode::FormatVersion,
                "manifest format_version " + std::to_string(manifest.format_version) +
                    " is not understood by this binary (" + std::to_string(FORMAT_VERSION) + ")",
                std::string(MANIFEST_FILE)),
            std::move(empty_report));
    }
    if (manifest.schema_version != SCHEMA_VERSION) {
        return make_refused(
            Refusal::make(
                RefusalCode::SchemaVersion,
                "manifest schema_version " + std::to_string(manifest.schema_version) +
                    " is not understood by this binary (" + std::to_string(SCHEMA_VERSION) + ")",
                std::string(MANIFEST_FILE)),
            std::move(empty_report));
    }

    RepairReport report;
    std::set<std::string> listed;
    for (const auto& m : manifest.members) {
        listed.insert(m.rel_path);
    }
    for (const auto& orphan : orphan_members(bundle, listed)) {
        report.warnings.push_back(
            "orphan member " + orphan + " is on disk but not listed in " +
            std::string(MANIFEST_FILE) +
            ": ignored, not merged (evidence of an interrupted overwrite)");
    }

    // ---------------------------------------------------------------- L4 + L5
    std::vector<Loaded> loaded;
    loaded.reserve(manifest.members.size());
    struct MemberFailure {
        SectionKind kind;
        std::string rel_path;
        Refusal refusal;
    };
    std::vector<MemberFailure> failures;

    for (const auto& member : manifest.members) {
        LoadMemberResult res = load_member(bundle, member, manifest);
        if (res.loaded.has_value()) {
            loaded.push_back(std::move(*res.loaded));
        } else if (res.refusal.has_value()) {
            failures.push_back(MemberFailure{member.kind, member.rel_path, std::move(*res.refusal)});
        }
    }

    // Any non-worker failure is an immediate refusal.
    for (const auto& f : failures) {
        if (f.kind != SectionKind::Worker) {
            return make_refused(f.refusal, std::move(report));
        }
    }

    std::vector<const MemberFailure*> worker_failures;
    for (const auto& f : failures) {
        if (f.kind == SectionKind::Worker) {
            worker_failures.push_back(&f);
        }
    }

    if (worker_failures.size() > 1) {
        const auto* first = worker_failures[0];
        std::vector<std::string> others;
        for (std::size_t i = 1; i < worker_failures.size(); ++i) {
            others.push_back(worker_failures[i]->rel_path);
        }
        Refusal r = Refusal::make(
            first->refusal.code,
            first->refusal.message + "; and " + std::to_string(others.size()) +
                " more worker member(s) failed verification (" + join_strings(others, ", ") +
                "), so the single corrupt-worker tolerance of A §7.5 does not apply",
            first->rel_path);
        return make_refused(r, std::move(report));
    }

    std::vector<WorkerSection> unrecoverable;
    if (!worker_failures.empty()) {
        const auto* f = worker_failures[0];
        const std::string key = worker_key_from_rel_path(f->rel_path);
        report.warnings.push_back("worker member " + f->rel_path + ": " + f->refusal.message);
        report.notices.push_back(NonRestorableNotice{
            NonRestorableKind::WorkerHistory,
            key,
            "worker member " + f->rel_path + " failed verification: " + f->refusal.message,
        });
        unrecoverable.push_back(unrecoverable_worker(key, f->refusal));
    }

    std::optional<ManagerSection> manager_opt;
    std::optional<UiSection> ui_opt;
    std::vector<WorkerSection> workers;
    for (auto& entry : loaded) {
        switch (entry.kind) {
            case SectionKind::Manager:
                manager_opt = std::move(entry.manager);
                break;
            case SectionKind::Ui:
                ui_opt = std::move(entry.ui);
                break;
            case SectionKind::Worker:
                if (entry.worker.has_value()) {
                    workers.push_back(std::move(*entry.worker));
                }
                break;
        }
    }
    for (auto& w : unrecoverable) {
        workers.push_back(std::move(w));
    }
    std::sort(workers.begin(), workers.end(),
              [](const WorkerSection& a, const WorkerSection& b) {
                  return a.worker_key < b.worker_key;
              });

    if (!manager_opt.has_value()) {
        return make_refused(
            Refusal::make(RefusalCode::MissingMember,
                          std::string(MANAGER_FILE) + " is listed by " +
                              std::string(MANIFEST_FILE) + " but was never loaded",
                          std::string(MANAGER_FILE)),
            std::move(report));
    }
    ManagerSection manager = std::move(*manager_opt);
    UiSection ui = ui_opt.has_value() ? std::move(*ui_opt) : UiSection{};

    // ---------------------------------------------------------------- L6
    report.pinned_prefix_end_expected = manager.pinned_prefix_end;
    report.pinned_prefix_end_actual =
        static_cast<std::uint32_t>(pinned_prefix_end_records(manager.messages));
    if (auto pin_err = verify_pins(manager, PinStage::Stored)) {
        return make_refused(*pin_err, std::move(report));
    }
    report.pins_verified = true;

    // ---------------------------------------------------------------- L7
    if (auto struct_err = structural_violation(manager, ui, workers, manifest)) {
        return make_refused(*struct_err, std::move(report));
    }

    // ---------------------------------------------------------------- L8
    manager::ContextEngine scratch(manager.max_context_tokens > 0 ? manager.max_context_tokens : 1);
    const std::size_t pinned_before = pinned_prefix_end_records(manager.messages);
    NormalizeInternalResult mgr_norm = run_normalize(
        manager.messages, manager.dangling, manager.pin_witness, pinned_before, scratch);
    if (mgr_norm.refusal.has_value()) {
        if (mgr_norm.refusal->code == RefusalCode::NormalizationUnstable) {
            report.normalization_passes = PASS_SET_RUNS;
        }
        report.normalization_stable = false;
        return make_refused(*mgr_norm.refusal, std::move(report));
    }
    report.manager_messages_before = mgr_norm.report.messages_before;
    report.manager_messages_after = mgr_norm.report.messages_after;
    report.pinned_prefix_end_actual =
        static_cast<std::uint32_t>(mgr_norm.report.pinned_prefix_end_after);
    fold_pass_set(report, MANAGER_FILE, "manager", mgr_norm.report, mgr_norm.records,
                  std::nullopt);
    dispatched_dangling(report, "manager", manager.dangling);

    ManagerSection normalized = manager;
    normalized.messages = std::move(mgr_norm.records);

    // N3 pinned-prefix re-verification on the installed vector.
    if (auto pin_err = verify_pins(normalized, PinStage::Installed)) {
        report.pins_verified = false;
        return make_refused(*pin_err, std::move(report));
    }
    report.pins_verified = true;

    for (auto& worker : workers) {
        if (worker.status == WorkerStatus::Unrecoverable) {
            continue;
        }
        std::vector<MessageRecord> stored = std::move(worker.history);
        worker.history.clear();
        manager::ContextEngine worker_scratch(worker.context_tokens > 0 ? worker.context_tokens : 1);
        const PinWitness witness = witness_of(stored).value_or(PinWitness{0, 0});
        const std::string subject = "worker " + worker.worker_key;
        const std::string member = worker_rel_path(worker.worker_key);
        NormalizeInternalResult w_norm = run_normalize(
            stored, worker.dangling, witness, pinned_prefix_end_records(stored), worker_scratch);
        if (w_norm.refusal.has_value()) {
            w_norm.refusal->member = member;
            if (w_norm.refusal->code == RefusalCode::NormalizationUnstable) {
                report.normalization_passes = PASS_SET_RUNS;
            }
            report.normalization_stable = false;
            return make_refused(*w_norm.refusal, std::move(report));
        }
        fold_pass_set(report, member, subject, w_norm.report, w_norm.records,
                      worker.worker_key);
        dispatched_dangling(report, subject, worker.dangling);
        worker.history = std::move(w_norm.records);
    }

    // N6 witness cross-check.
    n6_witness_warnings(report, normalized, manager, workers);

    // ---------------------------------------------------------------- L9
    report.ui_lines_restored = ui.journal.size();
    for (const auto& w : workers) {
        if (w.status == WorkerStatus::Unrecoverable) {
            report.workers_unrecoverable.push_back(w.worker_key);
        } else {
            ++report.workers_restored;
        }
    }

    announce_verdict(report, bundle);

    const ProcessEnding ending = derive_ending(manifest.ending);

    RestoredSession session;
    session.session_id = manifest.session_id;
    session.manager = std::move(normalized);
    session.ui = std::move(ui);
    session.workers = std::move(workers);
    session.identity_floors = manifest.identity_floors;
    session.manifest = manifest;
    session.bundle = bundle;

    RestoreOutcome out;
    out.bundle = bundle;
    out.ending = ending;
    out.report = std::move(report);
    if (!out.report.workers_unrecoverable.empty()) {
        out.kind = RestoreOutcomeKind::PartiallyRestored;
        out.unrecoverable_workers = out.report.workers_unrecoverable;
    } else {
        out.kind = RestoreOutcomeKind::Restored;
    }
    out.session = std::move(session);
    return out;
}

} // namespace marmel::session

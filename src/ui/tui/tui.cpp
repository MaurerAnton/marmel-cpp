// SPDX-License-Identifier: AGPL-3.0-only
// Interactive TUI renderer: multi-line undo/redo composer, 4 view modes (M1-M4),
// Help & Confirm overlays, slash commands, worker activity & plan panes, and
// session capture/restore hooks.
// Rust origin: src/ui/tui/{mod,events,render}.rs + src/ui/tui/components/*.rs.

#include "marmel/ui/tui/tui.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/harness/workspace.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/markers.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/plan_parse.hpp"
#include "marmel/session/session.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/ui/helpers.hpp"
#include "marmel/ui/session.hpp"
#include "marmel/ui/tui/formatting.hpp"
#include "marmel/ui/tui/theme.hpp"

namespace marmel::ui::tui {

namespace {

// ── Utility helpers ──────────────────────────────────────────────────────────

std::vector<std::string_view> split_lines_view(std::string_view s) {
    std::vector<std::string_view> out;
    if (s.empty()) return out;
    std::size_t start = 0;
    while (start <= s.size()) {
        const std::size_t nl = s.find('\n', start);
        if (nl == std::string_view::npos) {
            std::string_view line = s.substr(start);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            out.push_back(line);
            break;
        }
        std::string_view line = s.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        out.push_back(line);
        start = nl + 1;
        if (start == s.size()) break;
    }
    return out;
}

std::string first_line_of(std::string_view s) {
    const auto lines = split_lines_view(s);
    return lines.empty() ? std::string{} : std::string(lines.front());
}

std::string expand_tabs(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\t') out.append("    ");
        else out.push_back(c);
    }
    return out;
}

std::string format_count(std::size_t n) {
    char buf[64];
    if (n >= 1'000'000) {
        std::snprintf(buf, sizeof(buf), "%.1fM", static_cast<double>(n) / 1'000'000.0);
    } else if (n >= 1'000) {
        std::snprintf(buf, sizeof(buf), "%.1fk", static_cast<double>(n) / 1'000.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%zu", n);
    }
    return buf;
}

std::string format_duration_human(std::uint64_t secs) {
    if (secs < 60) {
        return std::to_string(secs) + "s";
    }
    if (secs < 3600) {
        const std::uint64_t m = secs / 60;
        const std::uint64_t s = secs % 60;
        return std::to_string(m) + "m " + std::to_string(s) + "s";
    }
    const std::uint64_t h = secs / 3600;
    const std::uint64_t m = (secs % 3600) / 60;
    const std::uint64_t s = secs % 60;
    return std::to_string(h) + "h " + std::to_string(m) + "m " + std::to_string(s) + "s";
}

std::string format_elapsed_worker(std::uint64_t secs) {
    if (secs >= 60) {
        return " " + std::to_string(secs / 60) + "m " + std::to_string(secs % 60) + "s";
    }
    return " " + std::to_string(secs) + "s";
}

std::size_t spans_width(const std::vector<Span>& spans) {
    std::size_t total = 0;
    for (const auto& sp : spans) total += sp.width();
    return total;
}

std::string spans_text(const std::vector<Span>& spans) {
    std::string out;
    for (const auto& sp : spans) out.append(sp.content);
    return out;
}

// Cell-granular clip with ellipsis (matching components/mod.rs fit_spans).
std::vector<Span> fit_spans(std::vector<Span> spans, std::uint16_t width) {
    const std::size_t limit = width;
    if (limit == 0) return {};
    if (spans_width(spans) <= limit) return spans;
    const std::uint16_t ell_w = static_cast<std::uint16_t>(display_width(theme::ELLIPSIS));
    const std::size_t budget = limit > ell_w ? (limit - ell_w) : 0;

    std::vector<Span> kept;
    std::size_t used = 0;
    bool stopped = false;
    for (auto& span : spans) {
        if (stopped) break;
        std::string piece;
        std::size_t piece_w = 0;
        std::size_t pos = 0;
        while (pos < span.content.size()) {
            const std::size_t cp_start = pos;
            const char32_t cp = text_util::next_utf8_codepoint(span.content, pos);
            const int raw_w = text_util::codepoint_display_width(cp);
            const std::size_t cw = raw_w > 0 ? static_cast<std::size_t>(raw_w) : 0;
            if (used + piece_w + cw > budget) {
                if (!piece.empty()) {
                    kept.push_back(Span::styled(std::move(piece), span.style));
                }
                stopped = true;
                break;
            }
            piece.append(span.content.substr(cp_start, pos - cp_start));
            piece_w += cw;
        }
        if (!piece.empty()) {
            kept.push_back(Span::styled(std::move(piece), span.style));
        }
        used += piece_w;
    }
    kept.push_back(Span::styled(std::string(theme::ELLIPSIS), Style{}.with_fg(Color::dark_gray())));
    return kept;
}

std::string fit_plain_width(std::string_view text, std::uint16_t width) {
    const auto fitted = fit_spans({Span::raw(std::string(text))}, width);
    return spans_text(fitted);
}

// ── Glyph helpers ────────────────────────────────────────────────────────────

struct GlyphInfo {
    std::string_view symbol;
    std::string_view label;
    Style style;
};

GlyphInfo glyph_done()   { return {"✓", "done",   Style{}.with_fg(Color::green())}; }
GlyphInfo glyph_active() { return {"▶", "running", Style{}.with_fg(Color::yellow()).bold()}; }
GlyphInfo glyph_pending(){ return {"⧗", "queued", Style{}.with_fg(Color::light_blue())}; }
GlyphInfo glyph_paused() { return {"⏸", "paused", Style{}.with_fg(Color::gray())}; }
GlyphInfo glyph_failed() { return {"✗", "failed", Style{}.with_fg(Color::red()).bold()}; }

bool is_failed_status_label(std::string_view label) {
    if (label.empty()) return false;
    const std::string lower = text_util::to_ascii_lower(label);
    return lower.starts_with("aborted") ||
           lower.starts_with("rejected") ||
           lower.starts_with("failed") ||
           lower.starts_with("replan required") ||
           lower.starts_with("interrupted by restart") ||
           lower.starts_with("retired after restart");
}

GlyphInfo worker_glyph(const SubagentDetail& row) {
    std::optional<std::string_view> lbl = row.status_label;
    if (!lbl.has_value() || lbl->empty()) {
        const auto entry = orchestrator::get_worker_entry(row.name);
        if (entry.has_value() && !entry->info.status.empty()) {
            lbl = entry->info.status;
        }
    }
    if (row.paused) return glyph_paused();
    if (row.queue.has_value()) return glyph_pending();
    if (row.is_active) return glyph_active();
    if (lbl.has_value() && is_failed_status_label(*lbl)) return glyph_failed();
    return glyph_done();
}

// ── Slash command table & suggestions ────────────────────────────────────────

struct SlashCommand {
    std::string_view name;
    std::string_view args;
    std::string_view effect;
};

const std::vector<SlashCommand>& slash_commands() {
    static const std::vector<SlashCommand> cmds = {
        {"/help", "", "print the key legend and this command table"},
        {"/thought", "", "toggle the thinking block (state chip)"},
        {"/follow", "on|off", "toggle transcript follow (Ctrl+F, LIVE / ↓ N new)"},
        {"/plan", "on|off", "toggle the Execution Plan pane (Ctrl+P)"},
        {"/workers", "on|off", "toggle the Workers pane (Ctrl+A)"},
        {"/mode", "transcript|plan|workers|split", "set the view mode (F3-F5); bare form prints it"},
        {"/error", "", "print the sticky last error and the log path"},
        {"/cancel", "<worker key or task id>", "cancel one worker (confirm)"},
        {"/cancel-all", "", "cancel every worker (confirm)"},
        {"/exit", "", "quit the session (confirm)"},
        {"/quit", "", "quit the session (confirm)"},
        {"/q", "", "quit the session (confirm)"},
        {"/abort", "", "quit the session (confirm)"},
        {"/stop", "", "quit the session (confirm)"},
        {":q", "", "quit the session (confirm), as /quit does"},
        {":q!", "", "quit the session (confirm), as /quit does"},
        {"/reset", "", "clear plan, session bundle, steering history and transcript (confirm)"},
        {"/reset_plan", "", "same as /reset"},
        {"/reset-plan", "", "same as /reset"},
        {"/clear_plan", "", "same as /reset"},
        {"/clear-plan", "", "same as /reset"},
        {"/reset_execution_plan", "", "same as /reset"},
    };
    return cmds;
}

std::optional<std::string> command_token(std::string_view buffer) {
    const std::string line1 = first_line_of(buffer);
    const std::string_view trimmed = text_util::trim_start(line1);
    if (trimmed.empty() || trimmed[0] != '/') {
        return std::nullopt;
    }
    std::size_t end = 0;
    while (end < trimmed.size() && trimmed[end] != ' ' && trimmed[end] != '\t') {
        ++end;
    }
    if (end == 0) return std::nullopt;
    return std::string(trimmed.substr(0, end));
}

bool has_prefix_ci(std::string_view haystack, std::string_view needle) {
    if (needle.size() > haystack.size()) return false;
    for (std::size_t i = 0; i < needle.size(); ++i) {
        const unsigned char a = static_cast<unsigned char>(haystack[i]);
        const unsigned char b = static_cast<unsigned char>(needle[i]);
        if (std::tolower(a) != std::tolower(b)) return false;
    }
    return true;
}

std::vector<const SlashCommand*> command_candidates(std::string_view token) {
    std::vector<const SlashCommand*> out;
    for (const auto& c : slash_commands()) {
        if (has_prefix_ci(c.name, token)) {
            out.push_back(&c);
        }
    }
    return out;
}

std::string shared_prefix(std::string_view a, std::string_view b) {
    std::size_t n = std::min(a.size(), b.size());
    std::size_t i = 0;
    while (i < n && a[i] == b[i]) ++i;
    return std::string(a.substr(0, i));
}

std::optional<std::string> suggest_command(std::string_view buffer) {
    const std::string line1 = first_line_of(buffer);
    if (line1.empty()) return std::nullopt;
    const std::string_view trimmed = text_util::trim_start(line1);
    for (char c : trimmed) {
        if (c == ' ' || c == '\t') return std::nullopt;
    }
    const auto token_opt = command_token(buffer);
    if (!token_opt.has_value()) return std::nullopt;
    const std::string& token = *token_opt;
    const auto matches = command_candidates(token);
    if (matches.empty()) return std::nullopt;
    if (matches.size() == 1) {
        if (matches[0]->name != token) return std::string(matches[0]->name);
        return std::nullopt;
    }
    std::string prefix(matches[0]->name);
    for (std::size_t i = 1; i < matches.size(); ++i) {
        prefix = shared_prefix(prefix, matches[i]->name);
    }
    if (text_util::utf8_char_count(prefix) > text_util::utf8_char_count(token)) {
        return prefix;
    }
    return std::nullopt;
}

std::optional<std::string> suggestion_row(std::string_view buffer) {
    const auto token_opt = command_token(buffer);
    if (!token_opt.has_value()) return std::nullopt;
    const std::string& token = *token_opt;
    const auto matches = command_candidates(token);
    if (matches.empty()) {
        return token + " is not a command";
    }
    if (matches.size() == 1) {
        const auto* c = matches[0];
        if (c->args.empty()) return std::string(c->name);
        return std::string(c->name) + " " + std::string(c->args);
    }
    if (auto comp = suggest_command(buffer); comp.has_value()) {
        std::string_view args;
        for (const auto* c : matches) {
            if (c->name == *comp) {
                args = c->args;
                break;
            }
        }
        const std::size_t more = matches.size() - 1;
        std::string out = *comp;
        if (!args.empty()) {
            out.push_back(' ');
            out.append(args);
        }
        out.append("  (" + std::to_string(more) + " more)  Tab");
        return out;
    }
    for (const auto* c : matches) {
        if (text_util::eq_ignore_ascii_case(c->name, token) && !c->args.empty()) {
            return std::string(c->name) + " " + std::string(c->args);
        }
    }
    return std::to_string(matches.size()) + " commands match " + token;
}

// ── Help legend & confirm text ───────────────────────────────────────────────

struct LegendRow {
    std::string_view keys;
    std::string_view action;
    std::string_view scope;
    std::string_view footer;
};

const std::vector<LegendRow>& legend_rows() {
    static const std::vector<LegendRow> rows = {
        {"Enter", "submit the composer", "composer", "Enter send"},
        {"Shift+Enter / Alt+Enter", "insert a newline", "composer", ""},
        {"Ctrl+Enter / Ctrl+J", "insert a newline", "composer", ""},
        {"Printable / paste", "insert in the composer, any focus", "composer", ""},
        {"Backspace / Delete", "edit the composer, any focus", "composer", ""},
        {"Ctrl+Z / Ctrl+Y", "undo / redo the draft", "composer", ""},
        {"Ctrl+Up / Ctrl+Down", "walk input history, in any focus", "composer", ""},
        {"Up / Down", "caret, else transcript by 1 · pane scroll by 1", "composer / pane", ""},
        {"Left / Right", "Workers roster selection · else caret", "composer / pane", ""},
        {"Home / End", "composer caret start/end · pane top/tail", "composer / pane", ""},
        {"PageUp / PageDown", "page the focused pane by 10, never the composer", "pane", ""},
        {"Tab / Shift+Tab", "cycle focus, and accept a completion", "global", "Tab focus"},
        {"F1 / ?", "open this overlay (`?` when empty)", "global", "F1 help"},
        {"F2", "cycle mode M4 → M1 → M2 → M3 (transcript left)", "global", "F2 mode"},
        {"F3 / F4 / F5", "go to Transcript / Plan / Workers", "global", "F3/F4/F5 panes"},
        {"Ctrl+P / Ctrl+A", "show the Plan / Workers pane", "global", "Ctrl+A/P panes"},
        {"Ctrl+T", "toggle the thinking chip", "global", ""},
        {"Ctrl+F", "toggle transcript follow", "global", ""},
        {"Ctrl+X", "cancel the selected worker (confirm)", "pane", "Ctrl+X cancel-worker"},
        {"Esc", "close overlay, else arm, else exit", "global", "Esc arm"},
        {"Ctrl+C", "same as Esc", "global", ""},
        {"Ctrl+D", "open the Quit confirm, never un-armed", "global", ""},
        {"Printable while armed", "disarm abort", "global", ""},
        {"y / n", "confirm / dismiss the pending action", "overlay", ""},
        {"Resize", "clamp the scroll offsets and redraw", "global", ""},
    };
    return rows;
}

const std::vector<std::string_view>& removed_bindings() {
    static const std::vector<std::string_view> items = {
        "mouse scroll / click — removed: mouse capture is never enabled, so the handler block was unreachable",
        "Ctrl+D as immediate exit — removed: Ctrl+D now opens the Quit confirm overlay",
        "bare stop / cancel / exit / quit / q / abort — removed: ordinary steering text; the slash forms open a confirm overlay",
        "Esc re-focusing Chat — removed: Esc closes an overlay or arms abort, it never changes focus",
        "3-row worker roster clamp — removed: every live worker is reachable",
        "bare x — removed: it armed on an empty draft in the Workers pane and swallowed the letter; Ctrl+X, or /cancel <worker key or task id>, now asks to cancel the selected worker (confirm)",
        "bare e — removed: it armed on an empty draft over a pane focus and swallowed the letter; /error prints the sticky last error from any focus",
        "plain Up / Down history recall — removed: it fired while the operator was scrolling a pane and replaced the draft; Ctrl+Up / Ctrl+Down walks the input history in every focus",
    };
    return items;
}

std::vector<std::string> legend_table_lines() {
    const auto& rows = legend_rows();
    std::size_t col = 0;
    for (const auto& r : rows) {
        col = std::max(col, display_width(r.keys));
    }
    col += 1;
    std::vector<std::string> out;
    out.reserve(rows.size());
    for (const auto& r : rows) {
        std::string line = std::string(r.keys);
        const std::size_t kw = display_width(r.keys);
        if (kw < col) line.append(col - kw, ' ');
        line.append(r.action);
        line.append(" (");
        line.append(r.scope);
        line.push_back(')');
        out.push_back(std::move(line));
    }
    return out;
}

std::vector<std::string> command_table_lines() {
    const auto& cmds = slash_commands();
    std::vector<std::string> names;
    names.reserve(cmds.size());
    std::size_t col = 0;
    for (const auto& c : cmds) {
        std::string n(c.name);
        if (!c.args.empty()) {
            n.push_back(' ');
            n.append(c.args);
        }
        col = std::max(col, display_width(n));
        names.push_back(std::move(n));
    }
    col += 1;
    std::vector<std::string> out;
    out.reserve(cmds.size());
    for (std::size_t i = 0; i < cmds.size(); ++i) {
        std::string line = names[i];
        const std::size_t nw = display_width(names[i]);
        if (nw < col) line.append(col - nw, ' ');
        line.append(cmds[i].effect);
        out.push_back(std::move(line));
    }
    return out;
}

std::string help_text_full() {
    std::vector<std::string> lines;
    lines.push_back("Keys");
    for (auto& l : legend_table_lines()) lines.push_back(std::move(l));
    lines.emplace_back();
    lines.push_back("Slash commands");
    for (auto& l : command_table_lines()) lines.push_back(std::move(l));
    lines.emplace_back();
    lines.push_back("Removed bindings");
    for (std::string_view b : removed_bindings()) {
        lines.push_back(std::string(theme::ELLIPSIS) + " " + std::string(b));
    }
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) out.push_back('\n');
        out.append(lines[i]);
    }
    return out;
}

std::string footer_legend_text(bool compact) {
    static const std::array<std::string_view, 7> WIDE_KEYS = {
        "F1 / ?", "Tab / Shift+Tab", "F2", "F3 / F4 / F5",
        "Ctrl+X", "Esc", "Ctrl+P / Ctrl+A",
    };
    static const std::array<std::string_view, 3> COMPACT_KEYS = {
        "F1 / ?", "Esc", "Enter",
    };
    const auto& rows = legend_rows();
    std::string out = " ";
    bool first = true;
    auto append_key = [&](std::string_view key) {
        for (const auto& r : rows) {
            if (r.keys == key && !r.footer.empty()) {
                if (!first) out.append("  ");
                out.append(r.footer);
                first = false;
                break;
            }
        }
    };
    if (compact) {
        for (auto k : COMPACT_KEYS) append_key(k);
    } else {
        for (auto k : WIDE_KEYS) append_key(k);
    }
    return out;
}

std::string confirm_text_for(ConfirmAction action,
                             std::optional<std::string_view> target_key = std::nullopt,
                             std::optional<std::string_view> pending_cmd = std::nullopt) {
    std::string out;
    switch (action) {
        case ConfirmAction::Abort:
            out = "Abort the current session?\nEnds the session and cancels every running worker.";
            break;
        case ConfirmAction::Exit:
            out = "Quit the session (Ctrl+D)\nEnds the session and cancels every running worker.";
            break;
        case ConfirmAction::Reset: {
            const std::string_view cmd =
                (pending_cmd.has_value() && !pending_cmd->empty()) ? *pending_cmd : "/reset";
            out = "Reset the execution plan (" + std::string(cmd) +
                  ")\nClears plan, session bundle, steering history and transcript, and tells the model.";
            break;
        }
        case ConfirmAction::CancelWorker: {
            const std::string_view target =
                (target_key.has_value() && !target_key->empty()) ? *target_key : "selected worker";
            out = "Cancel worker '" + std::string(target) +
                  "'?\nStops only this worker and leaves other active workers running.";
            break;
        }
        case ConfirmAction::CancelAll:
            out = "Cancel all active workers (/cancel-all)?\nStops every currently running background specialist.";
            break;
    }
    out.append("\ny / n — confirm / dismiss the pending action");
    return out;
}

std::string armed_confirm_text() {
    return "Abort armed — Esc / Ctrl+C again to abort\n"
           "any other key cancels the arm; Esc once closes this surface\n"
           "y / n — confirm / dismiss the pending action";
}

// ── Sticky error ─────────────────────────────────────────────────────────────

bool is_error_traffic_line(std::string_view line) {
    const std::string_view t = text_util::trim_start(line);
    return t.starts_with("LLM error") ||
           t.starts_with("System Error") ||
           t.starts_with("✗") ||
           t.find("LLM error:") != std::string_view::npos;
}

std::optional<StickyError> sticky_error_from(std::string_view text) {
    std::optional<std::string_view> first_err;
    for (std::string_view l : split_lines_view(text)) {
        if (is_error_traffic_line(l)) {
            first_err = text_util::trim(l);
            break;
        }
    }
    if (!first_err.has_value()) return std::nullopt;
    const std::string_view line = *first_err;
    const std::string lower = text_util::to_ascii_lower(line);
    std::string category;
    const std::size_t pos = lower.find("llm error:");
    if (pos != std::string::npos) {
        const std::string_view rest = text_util::trim(line.substr(pos + 10));
        std::size_t cut = rest.size();
        for (std::size_t i = 0; i < rest.size(); ++i) {
            if (rest[i] == '(' || rest[i] == ':') {
                cut = i;
                break;
            }
        }
        const std::string_view word = text_util::trim(rest.substr(0, cut));
        category = word.empty() ? "llm error" : std::string(word);
    } else if (line.starts_with("System Error")) {
        category = "System Error";
    } else if (line.starts_with("✗")) {
        std::string_view rest = line;
        if (rest.starts_with("✗")) rest.remove_prefix(3);
        rest = text_util::trim_start(rest);
        std::size_t end = 0;
        while (end < rest.size() && rest[end] != ' ' && rest[end] != '\t') ++end;
        category = end > 0 ? std::string(rest.substr(0, end)) : "error";
    } else {
        category = std::string(line);
    }
    return StickyError{std::move(category), std::string(text)};
}

// ── Log merge & row key resolution ───────────────────────────────────────────

constexpr std::size_t MAX_SUBAGENT_ROW_LOGS = 200;
constexpr std::size_t MAX_STEER_TRACES = 12;
constexpr std::size_t MAX_STEER_QUOTED_CHARS = 160;

std::vector<std::string> merge_logs(const std::vector<std::string>& existing,
                                    const std::vector<std::string>& incoming) {
    const bool incoming_wins = incoming.size() >= existing.size();
    const auto& base = incoming_wins ? incoming : existing;
    const auto& other = incoming_wins ? existing : incoming;
    std::vector<std::string> merged = base;
    std::set<std::string> seen(merged.begin(), merged.end());
    for (const auto& line : other) {
        if (seen.insert(line).second) {
            merged.push_back(line);
        }
    }
    if (merged.size() > MAX_SUBAGENT_ROW_LOGS) {
        merged.erase(merged.begin(), merged.begin() + static_cast<std::ptrdiff_t>(merged.size() - MAX_SUBAGENT_ROW_LOGS));
    }
    return merged;
}

std::string resolve_row_key_in(const std::vector<SubagentDetail>& rows, std::string_view tag) {
    if (!tag.empty()) {
        for (const auto& r : rows) {
            if (r.name == tag) return r.name;
        }
        const std::size_t hash = tag.find('#');
        const std::string_view natural = (hash == std::string_view::npos) ? tag : tag.substr(0, hash);
        for (const auto& r : rows) {
            if (r.name == natural) return r.name;
        }
        for (const auto& r : rows) {
            if (r.name.starts_with(tag) && r.name.size() > tag.size() && r.name[tag.size()] == '-') {
                return r.name;
            }
        }
        for (const auto& r : rows) {
            if (r.task_id.has_value() && *r.task_id == tag) return r.name;
        }
    }
    return std::string(tag);
}

std::string steer_transcript_line(const SteerTrace& trace) {
    // Collapse whitespace.
    std::string collapsed;
    bool in_ws = false;
    for (char c : trace.text) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            in_ws = true;
        } else {
            if (in_ws && !collapsed.empty()) collapsed.push_back(' ');
            in_ws = false;
            collapsed.push_back(c);
        }
    }
    std::string quoted;
    std::size_t pos = 0;
    std::size_t count = 0;
    while (pos < collapsed.size()) {
        if (count >= MAX_STEER_QUOTED_CHARS) {
            quoted.append(theme::ELLIPSIS);
            break;
        }
        std::size_t p = pos;
        (void)text_util::next_utf8_codepoint(collapsed, p);
        quoted.append(collapsed.substr(pos, p - pos));
        pos = p;
        ++count;
    }
    std::string notice;
    if (trace.notice_id.has_value()) {
        notice = " (notice id " + *trace.notice_id + ")";
    }
    return std::string("[Steer ") + std::string(steer_stage_label(trace.stage)) + " → " +
           trace.target + "] " + quoted + " — " + trace.reason + notice;
}

std::size_t estimate_stream_tokens(std::string_view text) {
    if (text.empty()) return 0;
    if (text.size() <= 4) return 1;
    return (text.size() + 3) / 4;
}

bool is_think_tag_line(std::string_view raw) {
    const std::string_view t = text_util::trim(raw);
    return t == "<think>" || t == "</think>" || t == "<thought>" ||
           t == "</thought>" || t == "<think></think>" || t == "<thought></thought>";
}

std::vector<Line> verdict_mark_lines(std::vector<Line> lines) {
    for (auto& line : lines) {
        const std::string txt(text_util::trim_start(line.plain_text()));
        std::optional<std::pair<GlyphInfo, bool>> match; // (glyph, failed style)
        auto leads = [&](std::string_view tok) {
            if (txt.size() < tok.size() || !text_util::eq_ignore_ascii_case(txt.substr(0, tok.size()), tok)) {
                return false;
            }
            if (txt.size() > tok.size()) {
                const unsigned char next = static_cast<unsigned char>(txt[tok.size()]);
                if (std::isalnum(next) != 0 || next == '_') return false;
            }
            return true;
        };
        if (leads(markers::MARKER_REPLAN)) {
            match = {glyph_pending(), false};
        } else if (leads(markers::MARKER_FAILED) && markers::has_failure_marker(txt)) {
            match = {glyph_failed(), true};
        } else if (markers::starts_with_complete(txt)) {
            match = {glyph_done(), false};
        } else if (leads(markers::REVOCATION_TOKEN)) {
            match = {GlyphInfo{"✗", "revoked", Style{}.with_fg(Color::gray()).bold()}, false};
        }
        if (match.has_value()) {
            Line marked;
            marked.spans.push_back(Span::styled(std::string(match->first.symbol), match->first.style));
            marked.spans.push_back(Span::styled(" ", Style{}.with_fg(Color::dark_gray())));
            for (const auto& sp : line.spans) {
                marked.spans.push_back(Span::styled(sp.content, sp.style.patch(match->first.style)));
            }
            line = std::move(marked);
        }
    }
    return lines;
}

std::vector<Line> steer_mark_lines(std::vector<Line> lines) {
    for (auto& line : lines) {
        const std::string txt = line.plain_text();
        if (!txt.starts_with("[Steer ")) continue;
        const std::string_view rest = std::string_view(txt).substr(7);
        std::optional<SteerStage> st;
        if (rest.starts_with("queued")) st = SteerStage::Queued;
        else if (rest.starts_with("delivered")) st = SteerStage::Delivered;
        else if (rest.starts_with("not delivered")) st = SteerStage::Revoked;
        if (!st.has_value()) continue;
        Style patch_style;
        switch (*st) {
            case SteerStage::Queued: patch_style = Style{}.with_fg(Color::light_blue()); break;
            case SteerStage::Delivered: patch_style = Style{}.with_fg(Color::green()); break;
            case SteerStage::Revoked: patch_style = Style{}.with_fg(Color::gray()).bold(); break;
        }
        for (auto& sp : line.spans) {
            sp.style = sp.style.patch(patch_style);
        }
    }
    return lines;
}

std::string role_label_for(const SubagentDetail& row) {
    const auto entry = orchestrator::get_worker_entry(row.name);
    if (entry.has_value() && !entry->info.agent_name.empty()) {
        return entry->info.agent_name;
    }
    const std::string_view key0(row.name);
    const std::size_t hash = key0.find('#');
    const std::string_view key = (hash == std::string_view::npos) ? key0 : key0.substr(0, hash);
    const std::size_t dash_t = key.find("-t-");
    if (dash_t != std::string_view::npos && dash_t > 0) {
        return std::string(key.substr(0, dash_t));
    }
    return std::string(key);
}

std::vector<Span> worker_row_spans(const SubagentDetail& row) {
    const GlyphInfo g = worker_glyph(row);
    std::vector<Span> spans;
    spans.push_back(Span::styled(std::string(g.symbol) + " " + std::string(g.label), g.style));
    if (row.queue.has_value() && row.is_active) {
        spans.push_back(Span::styled(
            " " + std::to_string(row.queue->position) + "/" + std::to_string(row.queue->of),
            Style{}.with_fg(Color::light_blue())));
    }
    const Style name_style = row.is_active ? Style{} : Style{}.with_fg(Color::dark_gray());
    spans.push_back(Span::styled(" " + role_label_for(row), name_style));
    if (row.task_id.has_value() && !row.task_id->empty()) {
        spans.push_back(Span::styled(" " + *row.task_id, Style{}.with_fg(Color::dark_gray())));
    }
    if (row.validation_rounds > 0) {
        spans.push_back(Span::styled(" val " + std::to_string(row.validation_rounds), Style{}.with_fg(Color::light_red())));
    }
    std::uint64_t elapsed = 0;
    if (row.is_active) {
        elapsed = static_cast<std::uint64_t>(row.worked_duration.count() / 1000);
        if (row.started_at.has_value()) {
            elapsed += static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - *row.started_at).count());
        }
    } else {
        elapsed = static_cast<std::uint64_t>(row.worked_duration.count() / 1000);
    }
    if (elapsed > 0) {
        spans.push_back(Span::styled(format_elapsed_worker(elapsed), Style{}.with_fg(Color::dark_gray())));
    }
    if (row.context_tokens > 0) {
        spans.push_back(Span::styled(" " + format_count(row.context_tokens) + " ctx", Style{}.with_fg(Color::dark_gray())));
    }
    return spans;
}

std::size_t roster_window_lower_upper(std::size_t rows, std::size_t selected, std::size_t height,
                                      std::size_t& lower_out, std::size_t& upper_out) {
    if (height == 0 || rows == 0) {
        lower_out = 0;
        upper_out = 0;
        return 0;
    }
    const std::size_t tail = rows > height ? (rows - height) : 0;
    const std::size_t sel = std::min(selected, rows - 1);
    lower_out = sel > (height - 1) ? (sel - (height - 1)) : 0;
    upper_out = std::min(tail, sel);
    return 0;
}

} // namespace

// ════════════════════════════════════════════════════════════════════════════
// TextComposer
// ════════════════════════════════════════════════════════════════════════════

TextComposer::TextComposer() : lines_(1) {}

std::string TextComposer::text() const {
    std::string out;
    for (std::size_t i = 0; i < lines_.size(); ++i) {
        if (i > 0) out.push_back('\n');
        out.append(lines_[i]);
    }
    return out;
}

void TextComposer::set_text(std::string_view t) {
    lines_.clear();
    if (t.empty()) {
        lines_.emplace_back();
    } else {
        std::size_t start = 0;
        while (start <= t.size()) {
            const std::size_t nl = t.find('\n', start);
            if (nl == std::string_view::npos) {
                lines_.emplace_back(t.substr(start));
                break;
            }
            lines_.emplace_back(t.substr(start, nl - start));
            start = nl + 1;
        }
    }
    row_ = lines_.size() - 1;
    col_ = lines_[row_].size();
    undo_stack_.clear();
    redo_stack_.clear();
}

void TextComposer::set_text_and_cursor(std::string_view t, std::size_t byte_offset) {
    lines_.clear();
    if (t.empty()) {
        lines_.emplace_back();
    } else {
        std::size_t start = 0;
        while (start <= t.size()) {
            const std::size_t nl = t.find('\n', start);
            if (nl == std::string_view::npos) {
                lines_.emplace_back(t.substr(start));
                break;
            }
            lines_.emplace_back(t.substr(start, nl - start));
            start = nl + 1;
        }
    }
    undo_stack_.clear();
    redo_stack_.clear();

    std::size_t off = std::min(byte_offset, t.size());
    off = text_util::floor_char_boundary(t, off);
    std::size_t acc = 0;
    row_ = 0;
    col_ = 0;
    for (std::size_t r = 0; r < lines_.size(); ++r) {
        const std::size_t line_end = acc + lines_[r].size();
        if (off <= line_end) {
            row_ = r;
            col_ = off - acc;
            if (!text_util::is_char_boundary(lines_[r], col_)) {
                col_ = text_util::floor_char_boundary(lines_[r], col_);
            }
            return;
        }
        acc = line_end + 1;
    }
    row_ = lines_.size() - 1;
    col_ = lines_[row_].size();
}

std::size_t TextComposer::cursor_byte_offset() const {
    std::size_t acc = 0;
    for (std::size_t r = 0; r < row_ && r < lines_.size(); ++r) {
        acc += lines_[r].size() + 1;
    }
    return acc + std::min(col_, lines_[row_].size());
}

void TextComposer::clamp_cursor() {
    if (lines_.empty()) {
        lines_.emplace_back();
    }
    if (row_ >= lines_.size()) {
        row_ = lines_.size() - 1;
    }
    if (col_ > lines_[row_].size()) {
        col_ = lines_[row_].size();
    }
    if (!text_util::is_char_boundary(lines_[row_], col_)) {
        col_ = text_util::floor_char_boundary(lines_[row_], col_);
    }
}

void TextComposer::push_undo() {
    undo_stack_.push_back(Snapshot{lines_, row_, col_});
    redo_stack_.clear();
}

void TextComposer::insert_char(char32_t cp) {
    std::string enc;
    if (cp < 0x80) {
        enc.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        enc.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        enc.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        enc.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        enc.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        enc.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        enc.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        enc.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        enc.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        enc.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    insert_str(enc);
}

void TextComposer::insert_str(std::string_view s) {
    if (s.empty()) return;
    clamp_cursor();
    push_undo();
    if (s.find('\n') == std::string_view::npos) {
        lines_[row_].insert(col_, s);
        col_ += s.size();
        return;
    }
    std::vector<std::string> new_lines;
    std::size_t start = 0;
    while (true) {
        const std::size_t nl = s.find('\n', start);
        if (nl == std::string_view::npos) {
            new_lines.emplace_back(s.substr(start));
            break;
        }
        new_lines.emplace_back(s.substr(start, nl - start));
        start = nl + 1;
    }
    std::string& orig = lines_[row_];
    const std::string tail = orig.substr(col_);
    orig.resize(col_);
    orig.append(new_lines[0]);
    const std::size_t end_row = row_ + (new_lines.size() - 1);
    const std::size_t end_col = new_lines.back().size();
    new_lines.back().append(tail);
    if (new_lines.size() > 1) {
        lines_.insert(lines_.begin() + static_cast<std::ptrdiff_t>(row_ + 1),
                      new_lines.begin() + 1, new_lines.end());
    }
    row_ = end_row;
    col_ = end_col;
}

void TextComposer::insert_newline() {
    clamp_cursor();
    push_undo();
    std::string& line = lines_[row_];
    const std::string tail = line.substr(col_);
    line.resize(col_);
    lines_.insert(lines_.begin() + static_cast<std::ptrdiff_t>(row_ + 1), tail);
    ++row_;
    col_ = 0;
}

void TextComposer::backspace() {
    clamp_cursor();
    if (col_ > 0) {
        push_undo();
        std::string& line = lines_[row_];
        std::size_t prev = col_ - 1;
        while (prev > 0 && (static_cast<unsigned char>(line[prev]) & 0xC0u) == 0x80u) {
            --prev;
        }
        line.erase(prev, col_ - prev);
        col_ = prev;
    } else if (row_ > 0) {
        push_undo();
        const std::string prev_line = std::move(lines_[row_]);
        lines_.erase(lines_.begin() + static_cast<std::ptrdiff_t>(row_));
        --row_;
        col_ = lines_[row_].size();
        lines_[row_].append(prev_line);
    }
}

void TextComposer::del() {
    clamp_cursor();
    std::string& line = lines_[row_];
    if (col_ < line.size()) {
        push_undo();
        std::size_t next = col_ + 1;
        while (next < line.size() && (static_cast<unsigned char>(line[next]) & 0xC0u) == 0x80u) {
            ++next;
        }
        line.erase(col_, next - col_);
    } else if (row_ + 1 < lines_.size()) {
        push_undo();
        lines_[row_].append(lines_[row_ + 1]);
        lines_.erase(lines_.begin() + static_cast<std::ptrdiff_t>(row_ + 1));
    }
}

void TextComposer::move_left() {
    clamp_cursor();
    if (col_ > 0) {
        const std::string& line = lines_[row_];
        std::size_t prev = col_ - 1;
        while (prev > 0 && (static_cast<unsigned char>(line[prev]) & 0xC0u) == 0x80u) {
            --prev;
        }
        col_ = prev;
    } else if (row_ > 0) {
        --row_;
        col_ = lines_[row_].size();
    }
}

void TextComposer::move_right() {
    clamp_cursor();
    const std::string& line = lines_[row_];
    if (col_ < line.size()) {
        std::size_t next = col_ + 1;
        while (next < line.size() && (static_cast<unsigned char>(line[next]) & 0xC0u) == 0x80u) {
            ++next;
        }
        col_ = next;
    } else if (row_ + 1 < lines_.size()) {
        ++row_;
        col_ = 0;
    }
}

void TextComposer::move_up() {
    clamp_cursor();
    if (row_ > 0) {
        --row_;
        col_ = std::min(col_, lines_[row_].size());
        if (!text_util::is_char_boundary(lines_[row_], col_)) {
            col_ = text_util::floor_char_boundary(lines_[row_], col_);
        }
    }
}

void TextComposer::move_down() {
    clamp_cursor();
    if (row_ + 1 < lines_.size()) {
        ++row_;
        col_ = std::min(col_, lines_[row_].size());
        if (!text_util::is_char_boundary(lines_[row_], col_)) {
            col_ = text_util::floor_char_boundary(lines_[row_], col_);
        }
    }
}

void TextComposer::move_home() {
    clamp_cursor();
    col_ = 0;
}

void TextComposer::move_end() {
    clamp_cursor();
    col_ = lines_[row_].size();
}

void TextComposer::kill_line_before() {
    clamp_cursor();
    if (col_ > 0) {
        push_undo();
        lines_[row_].erase(0, col_);
        col_ = 0;
    }
}

void TextComposer::kill_line_after() {
    clamp_cursor();
    if (col_ < lines_[row_].size()) {
        push_undo();
        lines_[row_].resize(col_);
    }
}

void TextComposer::clear() {
    if (is_empty()) return;
    push_undo();
    lines_.assign(1, std::string{});
    row_ = 0;
    col_ = 0;
}

bool TextComposer::undo() {
    if (undo_stack_.empty()) return false;
    redo_stack_.push_back(Snapshot{lines_, row_, col_});
    Snapshot prev = std::move(undo_stack_.back());
    undo_stack_.pop_back();
    lines_ = std::move(prev.lines);
    row_ = prev.row;
    col_ = prev.col;
    clamp_cursor();
    return true;
}

bool TextComposer::redo() {
    if (redo_stack_.empty()) return false;
    undo_stack_.push_back(Snapshot{lines_, row_, col_});
    Snapshot next = std::move(redo_stack_.back());
    redo_stack_.pop_back();
    lines_ = std::move(next.lines);
    row_ = next.row;
    col_ = next.col;
    clamp_cursor();
    return true;
}

// ════════════════════════════════════════════════════════════════════════════
// TuiRenderer
// ════════════════════════════════════════════════════════════════════════════

TuiRenderer::TuiRenderer(std::unique_ptr<TerminalBackend> backend) {
    if (!backend) {
        backend_ = std::make_unique<AnsiTerminal>();
    } else {
        backend_ = std::move(backend);
    }
    const auto now = std::chrono::steady_clock::now();
    last_render_at_ = now - std::chrono::seconds(10);
    last_plan_poll_ = now - std::chrono::seconds(10);
    boot_at_ = now;
}

TuiRenderer::~TuiRenderer() {
    shutdown();
}

bool TuiRenderer::init(std::string* err_out) {
    if (!backend_) {
        if (err_out) *err_out = "no terminal backend";
        return false;
    }
    if (!backend_->enter(err_out)) {
        return false;
    }
    initialized_ = true;

    // Read on-disk plan if present.
    const manager::Plan plan;
    if (const auto content = plan.read(); content.has_value() && !text_util::trim(*content).empty()) {
        plan_content_ = *content;
        show_plan_panel_ = true;
        had_active_plan_ = true;
        view_mode_ = view_mode_for_panes(show_plan_panel_, show_subagent_panel_);
    }
    dirty_ = true;
    return force_flush(err_out);
}

void TuiRenderer::shutdown() {
    if (!initialized_) return;
    initialized_ = false;
    if (backend_) {
        backend_->leave();
    }
}

void TuiRenderer::request_abort() {
    input_state_.aborted = true;
    abort_armed_at_.reset();
    if (confirm_action_ == ConfirmAction::Abort) {
        confirm_action_.reset();
        close_overlay();
    }
    dirty_ = true;
    orchestrator::cancel_all();
}

void TuiRenderer::clear_abort() {
    input_state_.aborted = false;
    input_state_.user_exit = false;
    abort_armed_at_.reset();
    if (confirm_action_ == ConfirmAction::Abort) {
        confirm_action_.reset();
        if (overlay_ == OverlayState::Confirm) close_overlay();
    }
    dirty_ = true;
    orchestrator::reset_cancellation();
}

void TuiRenderer::request_user_exit() {
    input_state_.aborted = true;
    input_state_.user_exit = true;
    abort_armed_at_.reset();
    status_line_ = "Aborted by user.";
    dirty_ = true;
    orchestrator::cancel_all();
}

void TuiRenderer::set_plan_content(std::string content) {
    plan_content_ = std::move(content);
    dirty_ = true;
}

void TuiRenderer::set_orchestrator_context(std::uint64_t tokens, std::size_t max_tokens) {
    orchestrator_context_tokens_ = tokens;
    if (max_tokens > 0) max_context_tokens_ = max_tokens;
    dirty_ = true;
}

void TuiRenderer::set_thinking_budgets(const config::Config& cfg) {
    const std::size_t global_budget =
        (cfg.max_thinking_tokens != config::DEFAULT_MAX_THINKING_TOKENS)
            ? cfg.max_thinking_tokens
            : (cfg.monitoring.has_value() ? cfg.monitoring->max_thinking_tokens : cfg.max_thinking_tokens);
    default_thinking_budget_ = global_budget;
    max_context_tokens_ = cfg.max_context_tokens;
    thinking_budgets_.clear();
    for (const auto& [role, spec] : cfg.orchestration.specialists) {
        if (spec.max_thinking_tokens.has_value()) {
            thinking_budgets_[role] = *spec.max_thinking_tokens;
        }
    }
}

void TuiRenderer::reset_active_agent() {
    active_agent_ = "Manager";
}

void TuiRenderer::note_steer(const SteerTrace& trace) {
    std::optional<std::size_t> known;
    for (std::size_t i = 0; i < steer_traces_.size(); ++i) {
        if (steer_traces_[i].text == trace.text && steer_traces_[i].target == trace.target) {
            known = i;
            break;
        }
    }
    if (!known.has_value() && trace.stage != SteerStage::Queued) {
        for (std::size_t i = 0; i < steer_traces_.size(); ++i) {
            if (steer_traces_[i].stage == SteerStage::Queued && steer_traces_[i].text == trace.text) {
                known = i;
                break;
            }
        }
    }
    if (known.has_value()) {
        auto& entry = steer_traces_[*known];
        if (entry.stage == trace.stage) {
            entry.reason = trace.reason;
            if (trace.notice_id.has_value()) entry.notice_id = trace.notice_id;
            dirty_ = true;
            return;
        }
        entry = trace;
    } else {
        steer_traces_.push_back(trace);
        if (steer_traces_.size() > MAX_STEER_TRACES) {
            steer_traces_.erase(steer_traces_.begin(),
                                steer_traces_.begin() + static_cast<std::ptrdiff_t>(steer_traces_.size() - MAX_STEER_TRACES));
        }
    }
    messages_.push_back(steer_transcript_line(trace));
    dirty_ = true;
}

void TuiRenderer::set_subagents(std::vector<SubagentDetail> incoming) {
    std::optional<std::string> activated_name;
    for (const auto& inc : incoming) {
        auto it = std::find_if(subagents_.begin(), subagents_.end(),
                               [&](const SubagentDetail& s) { return s.name == inc.name; });
        if (it != subagents_.end()) {
            const bool was_inactive = !it->is_active;
            it->is_active = inc.is_active;
            if (was_inactive && inc.is_active) activated_name = inc.name;
            it->logs = merge_logs(it->logs, inc.logs);
            it->started_at = inc.started_at;
            it->worked_duration = inc.worked_duration;
            if (inc.last_activity_at.has_value()) it->last_activity_at = inc.last_activity_at;
            if (inc.context_tokens > 0) it->context_tokens = inc.context_tokens;
            if (it->prompt.empty() && !inc.prompt.empty()) it->prompt = inc.prompt;
            if (inc.task_id.has_value()) it->task_id = inc.task_id;
            it->queue = inc.queue;
            it->paused = inc.paused;
            if (!inc.thinking.empty()) it->thinking = inc.thinking;
            if (!inc.content.empty()) it->content = inc.content;
        } else {
            if (inc.is_active) activated_name = inc.name;
            subagents_.push_back(inc);
        }
    }
    // Drop entries absent from authoritative list.
    subagents_.erase(std::remove_if(subagents_.begin(), subagents_.end(),
                                    [&](const SubagentDetail& s) {
                                        for (const auto& inc : incoming) {
                                            if (inc.name == s.name) return false;
                                        }
                                        return true;
                                    }),
                     subagents_.end());

    // Fold registry lifecycle metadata (D1).
    if (!subagents_.empty()) {
        const auto entries = orchestrator::list_all_workers();
        for (auto& row : subagents_) {
            for (const auto& e : entries) {
                if (e.key == row.name) {
                    row.status_label = e.info.status;
                    row.implementation_turns = e.info.implementation_turns;
                    row.validation_rounds = e.info.validation_rounds;
                    row.latest_validator_feedback = e.info.latest_validator_feedback;
                    break;
                }
            }
        }
    }

    const bool any_active = std::any_of(subagents_.begin(), subagents_.end(),
                                        [](const SubagentDetail& s) { return s.is_active; });
    if (any_active) {
        if (!show_subagent_panel_) {
            show_subagent_panel_ = true;
            view_mode_ = view_mode_for_panes(show_plan_panel_, show_subagent_panel_);
        }
        if (active_agent_ != "Manager") {
            const bool still_active = std::any_of(subagents_.begin(), subagents_.end(),
                                                  [&](const SubagentDetail& s) {
                                                      return s.name == active_agent_ && s.is_active;
                                                  });
            if (!still_active) {
                for (const auto& s : subagents_) {
                    if (s.is_active) {
                        active_agent_ = s.name;
                        break;
                    }
                }
            }
        }
    } else {
        active_agent_ = "Manager";
        if (status_line_.find("Active:") != std::string::npos ||
            status_line_.starts_with("Delegating to specialist")) {
            status_line_ = "Ready";
        }
        active_plan_task_.reset();
    }

    if (activated_name.has_value()) {
        for (std::size_t i = 0; i < subagents_.size(); ++i) {
            if (subagents_[i].name == *activated_name) {
                selected_subagent_idx_ = i;
                break;
            }
        }
    } else if (selected_subagent_idx_ >= subagents_.size()) {
        selected_subagent_idx_ = subagents_.empty() ? 0 : (subagents_.size() - 1);
    }
    dirty_ = true;
}

// ── View state transitions ──────────────────────────────────────────────────

void TuiRenderer::set_view_mode(ViewMode mode) {
    view_mode_ = mode;
    show_plan_panel_ = view_mode_plan_pane(mode);
    show_subagent_panel_ = view_mode_workers_pane(mode);
    if (!view_mode_presents(mode, focus_)) {
        cycle_focus_pane(true);
    }
    dirty_ = true;
}

void TuiRenderer::set_focus(FocusPane pane) {
    focus_ = pane;
    dirty_ = true;
}

void TuiRenderer::cycle_focus_pane(bool forward) {
    const auto ring = focus_pane_cycle_order();
    std::size_t at = 0;
    for (std::size_t i = 0; i < ring.size(); ++i) {
        if (ring[i] == focus_) {
            at = i;
            break;
        }
    }
    for (std::size_t step = 1; step <= ring.size(); ++step) {
        const std::size_t idx = forward
            ? ((at + step) % ring.size())
            : ((at + ring.size() - (step % ring.size())) % ring.size());
        if (view_mode_presents(view_mode_, ring[idx])) {
            set_focus(ring[idx]);
            return;
        }
    }
}

void TuiRenderer::set_follow(bool follow) {
    follow_ = follow;
    if (follow) {
        unread_since_unfollow_ = 0;
    }
    dirty_ = true;
}

void TuiRenderer::open_help() {
    help_open_ = true;
    overlay_ = overlay_for_surface(confirm_open_, help_open_);
    dirty_ = true;
}

void TuiRenderer::show_confirm(ConfirmAction action) {
    confirm_open_ = true;
    confirm_action_ = action;
    overlay_ = overlay_for_surface(confirm_open_, help_open_);
    dirty_ = true;
}

void TuiRenderer::close_overlay() {
    if (overlay_ == OverlayState::Confirm) {
        confirm_open_ = false;
        confirm_action_.reset();
        if (help_open_) {
            overlay_ = overlay_for_surface(false, true);
            dirty_ = true;
            return;
        }
        overlay_ = OverlayState::None;
    } else if (overlay_ == OverlayState::Help) {
        help_open_ = false;
        overlay_ = OverlayState::None;
    }
    dirty_ = true;
}

bool TuiRenderer::is_abort_armed() const {
    if (!abort_armed_at_.has_value()) return false;
    const auto elapsed = std::chrono::steady_clock::now() - *abort_armed_at_;
    return elapsed < std::chrono::seconds(3);
}

void TuiRenderer::disarm_abort_if_armed() {
    if (!is_abort_armed()) return;
    abort_armed_at_.reset();
    if (confirm_action_ == ConfirmAction::Abort) {
        confirm_action_.reset();
        if (overlay_ == OverlayState::Confirm) close_overlay();
    }
    status_line_ = "Abort cancelled.";
    dirty_ = true;
}

void TuiRenderer::refresh_steer_traces() {
    bool changed = false;
    for (auto& trace : steer_traces_) {
        if (trace.stage != SteerStage::Queued || !trace.notice_id.has_value()) {
            continue;
        }
        if (orchestrator::notice::get_worker_reply(*trace.notice_id).has_value()) {
            trace.stage = SteerStage::Delivered;
            trace.reason = "worker replied";
            changed = true;
            continue;
        }
        auto pending = orchestrator::notice::get_pending_notice(*trace.notice_id);
        if (!pending.has_value()) {
            trace.stage = SteerStage::Delivered;
            if (trace.reason.empty()) {
                trace.reason = "drained by worker";
            }
            changed = true;
        } else if (orchestrator::notice::is_notice_expired(*pending)) {
            trace.stage = SteerStage::Revoked;
            trace.reason = "notice expired";
            changed = true;
        }
    }
    if (changed) {
        dirty_ = true;
    }
}

// ── Animation & plan polling ────────────────────────────────────────────────

bool TuiRenderer::is_animating() const {
    for (const auto& s : subagents_) {
        if (s.is_active) return true;
    }
    if (!current_thought_.empty() || !current_content_.empty() || !steer_sentence_buffer_.empty()) {
        return true;
    }
    for (std::string_view kw : ACTIVITY_STATUS_KEYWORDS) {
        if (status_line_.find(kw) != std::string::npos) return true;
    }
    return false;
}

char TuiRenderer::current_spinner() const {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - boot_at_).count();
    const std::size_t idx = static_cast<std::size_t>((ms / 125) % static_cast<long long>(SPINNER_FRAMES.size()));
    return SPINNER_FRAMES[idx];
}

void TuiRenderer::poll_plan_file_if_due() {
    const auto now = std::chrono::steady_clock::now();
    if (now - last_plan_poll_ < std::chrono::milliseconds(250) && !plan_content_.empty()) {
        return;
    }
    last_plan_poll_ = now;

    const std::filesystem::path plan_path = std::filesystem::path(manager::MARMEL_DIR) / std::string(manager::PLAN_FILE);
    const std::filesystem::path archive_path = std::filesystem::path(manager::MARMEL_DIR) / std::string(manager::LATEST_ARCHIVE_FILE);

    std::error_code ec;
    const bool has_plan = std::filesystem::exists(plan_path, ec);
    const bool has_archive = std::filesystem::exists(archive_path, ec);

    if (has_plan) {
        std::ifstream ifs(plan_path);
        if (ifs) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            const std::string content = ss.str();
            const bool active = !text_util::trim(content).empty();
            if (content != plan_content_) {
                plan_content_ = content;
                dirty_ = true;
            }
            if (active && !had_active_plan_) {
                show_plan_panel_ = true;
                plan_scroll_ = 0;
                plan_auto_scroll_ = true;
                view_mode_ = view_mode_for_panes(show_plan_panel_, show_subagent_panel_);
                dirty_ = true;
            }
            had_active_plan_ = active;
        }
    } else if (has_archive) {
        std::ifstream ifs(archive_path);
        std::ostringstream ss;
        if (ifs) ss << ifs.rdbuf();
        const std::string content =
            "[Plan completed & archived to .marmel/archive/]\n\n" + ss.str();
        if (content != plan_content_) {
            plan_content_ = content;
            dirty_ = true;
        }
        if (!had_active_plan_) {
            show_plan_panel_ = true;
            plan_scroll_ = 0;
            plan_auto_scroll_ = true;
            view_mode_ = view_mode_for_panes(show_plan_panel_, show_subagent_panel_);
            dirty_ = true;
        }
        had_active_plan_ = true;
    } else {
        if (plan_content_ != "No active execution plan on disk." && plan_content_ != "No active execution plan.") {
            plan_content_ = "No active execution plan.";
            dirty_ = true;
        }
        had_active_plan_ = false;
    }
}

// ── Events from orchestrator/LLM ────────────────────────────────────────────

void TuiRenderer::on_event(const Event& event) {
    dirty_ = true;
    auto is_active_sub = [&]() {
        if (active_agent_ == "Manager") return false;
        return std::any_of(subagents_.begin(), subagents_.end(),
                           [&](const SubagentDetail& s) { return s.name == active_agent_ && s.is_active; });
    };
    auto append_steer = [&](std::string_view chunk) {
        if (chunk.empty()) return;
        const std::string prefix = "Marmennill: ";
        if (!messages_.empty() && messages_.back().starts_with(prefix)) {
            messages_.back().append(chunk);
        } else {
            std::string_view trimmed = chunk;
            while (!trimmed.empty() && trimmed.front() == '\n') trimmed.remove_prefix(1);
            messages_.push_back(prefix + std::string(trimmed));
        }
    };
    auto commit_turn = [&]() {
        if (!text_util::trim(steer_sentence_buffer_).empty()) {
            append_steer(text_util::trim(steer_sentence_buffer_));
        }
        steer_sentence_buffer_.clear();
        std::string acc;
        const std::string_view t = text_util::trim(current_thought_);
        if (!t.empty()) {
            acc.append("<think>\n").append(t).append("\n</think>\n");
            current_thought_.clear();
        }
        if (!current_content_.empty()) {
            acc.append(current_content_);
            current_content_.clear();
        }
        if (!text_util::trim(acc).empty()) {
            messages_.push_back(std::move(acc));
        }
    };

    switch (event.kind) {
        case EventKind::TokensIn:
            orchestrator_context_tokens_ = event.tokens;
            tokens_in_ += event.tokens;
            break;
        case EventKind::TokensOut:
            tokens_out_ += event.tokens;
            break;
        case EventKind::Message: {
            tokens_out_ += estimate_stream_tokens(event.text);
            if (is_active_sub()) {
                for (auto& s : subagents_) {
                    if (s.name == active_agent_) {
                        s.content.append(event.text);
                        s.last_activity_at = std::chrono::steady_clock::now();
                        break;
                    }
                }
            } else {
                active_agent_ = "Manager";
                current_content_.append(event.text);
            }
            break;
        }
        case EventKind::SteerResponse: {
            tokens_out_ += estimate_stream_tokens(event.text);
            steer_sentence_buffer_.append(event.text);
            auto sentences = extract_complete_sentences(steer_sentence_buffer_);
            for (const auto& s : sentences) append_steer(s);
            break;
        }
        case EventKind::Thinking: {
            tokens_out_ += estimate_stream_tokens(event.text);
            if (is_active_sub()) {
                for (auto& s : subagents_) {
                    if (s.name == active_agent_) {
                        s.thinking.append(event.text);
                        s.last_activity_at = std::chrono::steady_clock::now();
                        break;
                    }
                }
            } else {
                active_agent_ = "Manager";
                current_thought_.append(event.text);
            }
            break;
        }
        case EventKind::SubagentMessage: {
            tokens_out_ += estimate_stream_tokens(event.text);
            const std::string key = resolve_row_key_in(subagents_, event.agent_tag);
            subagent_turn_thinking_.erase(key);
            subagent_is_thinking_[key] = false;
            auto it = std::find_if(subagents_.begin(), subagents_.end(),
                                   [&](const SubagentDetail& s) { return s.name == key; });
            if (it == subagents_.end()) {
                SubagentDetail row;
                row.name = key;
                row.is_active = true;
                row.started_at = std::chrono::steady_clock::now();
                row.last_activity_at = row.started_at;
                subagents_.push_back(std::move(row));
                show_subagent_panel_ = true;
                view_mode_ = view_mode_for_panes(show_plan_panel_, show_subagent_panel_);
                selected_subagent_idx_ = subagents_.size() - 1;
                it = std::prev(subagents_.end());
            }
            it->content.append(event.text);
            it->last_activity_at = std::chrono::steady_clock::now();
            break;
        }
        case EventKind::SubagentThinking: {
            tokens_out_ += estimate_stream_tokens(event.text);
            const std::string key = resolve_row_key_in(subagents_, event.agent_tag);
            subagent_is_thinking_[key] = true;
            subagent_turn_thinking_[key].append(event.text);
            auto it = std::find_if(subagents_.begin(), subagents_.end(),
                                   [&](const SubagentDetail& s) { return s.name == key; });
            if (it == subagents_.end()) {
                SubagentDetail row;
                row.name = key;
                row.is_active = true;
                row.started_at = std::chrono::steady_clock::now();
                row.last_activity_at = row.started_at;
                subagents_.push_back(std::move(row));
                show_subagent_panel_ = true;
                view_mode_ = view_mode_for_panes(show_plan_panel_, show_subagent_panel_);
                selected_subagent_idx_ = subagents_.size() - 1;
                it = std::prev(subagents_.end());
            }
            it->thinking.append(event.text);
            it->last_activity_at = std::chrono::steady_clock::now();
            break;
        }
        case EventKind::SubagentStreamPause: {
            const std::string key = resolve_row_key_in(subagents_, event.agent_tag);
            for (auto& s : subagents_) {
                if (s.name == key) {
                    s.paused = event.paused;
                    s.last_activity_at = std::chrono::steady_clock::now();
                    break;
                }
            }
            break;
        }
        case EventKind::ToolCall: {
            tokens_out_ += estimate_stream_tokens(event.text);
            commit_turn();
            if (is_active_sub()) {
                subagent_turn_thinking_.erase(active_agent_);
                subagent_is_thinking_[active_agent_] = false;
                for (auto& s : subagents_) {
                    if (s.name == active_agent_) {
                        if (s.logs.empty() || s.logs.back() != event.text) {
                            s.logs.push_back(event.text);
                        }
                        s.last_activity_at = std::chrono::steady_clock::now();
                        break;
                    }
                }
            } else {
                active_agent_ = "Manager";
                messages_.push_back("[Tool Call] " + event.text);
            }
            break;
        }
        case EventKind::ToolResult: {
            commit_turn();
            last_plan_poll_ = std::chrono::steady_clock::now() - std::chrono::seconds(10);
            if (is_active_sub()) {
                for (auto& s : subagents_) {
                    if (s.name == active_agent_) {
                        if (s.logs.empty() || s.logs.back() != event.text) {
                            s.logs.push_back(event.text);
                        }
                        s.last_activity_at = std::chrono::steady_clock::now();
                        break;
                    }
                }
            } else {
                active_agent_ = "Manager";
                messages_.push_back("[Tool Result] " + event.text);
            }
            break;
        }
        case EventKind::Status: {
            if (!text_util::trim(steer_sentence_buffer_).empty()) {
                append_steer(text_util::trim(steer_sentence_buffer_));
            }
            steer_sentence_buffer_.clear();
            if (event.text == "Execution plan reset") {
                commit_turn();
                plan_content_ = "No active execution plan.";
                active_plan_task_.reset();
                had_active_plan_ = false;
                plan_start_time_.reset();
                plan_completed_time_.reset();
                plan_scroll_ = 0;
                plan_auto_scroll_ = false;
                steer_traces_.clear();
            }
            if (!is_abort_armed()) {
                status_line_ = first_line_of(event.text);
            }
            if (event.text.starts_with("[CLI]") ||
                event.text.starts_with("System Error") ||
                event.text.starts_with("LLM error")) {
                for (std::string_view l : split_lines_view(event.text)) {
                    messages_.emplace_back(l);
                }
                if (auto st = sticky_error_from(event.text); st.has_value()) {
                    if (!sticky_error_.has_value() || !(*sticky_error_ == *st)) {
                        sticky_error_ = std::move(*st);
                    }
                }
            }
            // Route status to subagent logs by prefix or active_agent.
            bool routed = false;
            for (auto& sa : subagents_) {
                const bool match =
                    event.text.starts_with(sa.name + ":") ||
                    event.text.starts_with(sa.name + " ") ||
                    event.text.find("for " + sa.name) != std::string::npos;
                if (match) {
                    std::string clean = event.text;
                    const std::string p1 = sa.name + ": ";
                    const std::string p2 = sa.name + ":";
                    if (clean.starts_with(p1)) clean = clean.substr(p1.size());
                    else if (clean.starts_with(p2)) clean = std::string(text_util::trim_start(clean.substr(p2.size())));
                    if (sa.logs.empty() || sa.logs.back() != clean) sa.logs.push_back(clean);
                    if (event.text.find("thinking / calling model") != std::string::npos ||
                        event.text.find("calling backend") != std::string::npos) {
                        subagent_turn_thinking_.erase(sa.name);
                        subagent_is_thinking_[sa.name] = false;
                    }
                    sa.last_activity_at = std::chrono::steady_clock::now();
                    routed = true;
                    break;
                }
            }
            if (!routed && active_agent_ != "Manager") {
                for (auto& sa : subagents_) {
                    if (sa.name == active_agent_ && sa.is_active) {
                        std::string clean = event.text;
                        const std::string p1 = sa.name + ": ";
                        const std::string p2 = sa.name + ":";
                        if (clean.starts_with(p1)) clean = clean.substr(p1.size());
                        else if (clean.starts_with(p2)) clean = std::string(text_util::trim_start(clean.substr(p2.size())));
                        if (sa.logs.empty() || sa.logs.back() != clean) sa.logs.push_back(clean);
                        if (event.text.find("thinking / calling model") != std::string::npos ||
                            event.text.find("calling backend") != std::string::npos) {
                            subagent_turn_thinking_.erase(sa.name);
                            subagent_is_thinking_[sa.name] = false;
                        }
                        sa.last_activity_at = std::chrono::steady_clock::now();
                        break;
                    }
                }
            }
            break;
        }
        case EventKind::Delegation: {
            commit_turn();
            if (!event.delegation.has_value()) break;
            const auto& d = *event.delegation;
            const std::string agent_name(agents::agent_as_str(d.agent));
            std::optional<std::string> clean_task;
            if (d.task.has_value()) {
                const std::string_view norm = task_id::normalize_task_id_ref(*d.task);
                if (!norm.empty()) clean_task = std::string(norm);
            }
            const std::string base_name = clean_task.has_value() ? (agent_name + "-" + *clean_task) : agent_name;
            const std::string name = resolve_row_key_in(subagents_, base_name);
            const std::string t = clean_task.value_or("(no task id)");

            auto upsert = [&](bool active, const std::string& log) {
                if (active) {
                    if (!show_subagent_panel_) {
                        show_subagent_panel_ = true;
                        view_mode_ = view_mode_for_panes(show_plan_panel_, show_subagent_panel_);
                    }
                }
                const auto now = std::chrono::steady_clock::now();
                auto it = std::find_if(subagents_.begin(), subagents_.end(),
                                       [&](const SubagentDetail& s) { return s.name == name; });
                if (it != subagents_.end()) {
                    if (it->is_active && !active) {
                        if (it->started_at.has_value()) {
                            it->worked_duration += std::chrono::duration_cast<std::chrono::milliseconds>(now - *it->started_at);
                            it->started_at.reset();
                        }
                    } else if (!it->is_active && active) {
                        it->started_at = now;
                    }
                    it->is_active = active;
                    if (!active) {
                        it->queue.reset();
                        it->paused = false;
                    }
                    it->last_activity_at = now;
                    it->logs.push_back(log);
                    if (active) selected_subagent_idx_ = static_cast<std::size_t>(it - subagents_.begin());
                } else {
                    SubagentDetail row;
                    row.name = name;
                    row.started_at = active ? std::optional(now) : std::nullopt;
                    row.last_activity_at = now;
                    row.logs.push_back(log);
                    row.is_active = active;
                    subagents_.push_back(std::move(row));
                    if (active) selected_subagent_idx_ = subagents_.size() - 1;
                }
            };

            switch (d.kind) {
                case orchestrator::DelegationEventKind::Started:
                    active_agent_ = name;
                    if (clean_task.has_value()) {
                        active_plan_task_ = *clean_task;
                        show_plan_panel_ = true;
                    }
                    upsert(true, "started task " + t);
                    subagent_turn_thinking_.erase(name);
                    subagent_is_thinking_[name] = false;
                    for (auto& s : subagents_) {
                        if (s.name == name) { s.task_id = clean_task; break; }
                    }
                    status_line_ = "Delegating to specialist " + name + " for " + t;
                    if (!composer_.is_empty() && focus_ == FocusPane::Input) {
                        /* keep draft untouched */
                    }
                    break;
                case orchestrator::DelegationEventKind::Completed:
                    upsert(false, "completed task " + t);
                    subagent_turn_thinking_.erase(name);
                    subagent_is_thinking_.erase(name);
                    last_plan_poll_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
                    messages_.push_back(clean_task.has_value()
                        ? ("[" + *clean_task + "] completed.")
                        : ("[" + agent_name + "] completed."));
                    if ((active_plan_task_.has_value() && clean_task.has_value() && *active_plan_task_ == *clean_task) ||
                        (!active_plan_task_.has_value() && !clean_task.has_value())) {
                        active_plan_task_.reset();
                        for (const auto& s : subagents_) {
                            if (s.is_active && s.name != name && s.task_id.has_value()) {
                                active_plan_task_ = s.task_id;
                                break;
                            }
                        }
                    }
                    {
                        std::vector<std::string> remaining;
                        for (const auto& s : subagents_) {
                            if (s.is_active && s.name != name) remaining.push_back(s.name);
                        }
                        if (!remaining.empty()) {
                            active_agent_ = remaining[0];
                            std::string joined;
                            for (std::size_t i = 0; i < remaining.size(); ++i) {
                                if (i > 0) joined.append(", ");
                                joined.append(remaining[i]);
                            }
                            status_line_ = name + " finished " + t + ". Active: " + joined;
                        } else {
                            active_agent_ = "Manager";
                            status_line_ = name + " finished task " + t;
                        }
                    }
                    break;
                case orchestrator::DelegationEventKind::Queued:
                    for (auto& s : subagents_) {
                        if (s.name == name) {
                            s.queue = QueueState{d.position, d.of};
                            s.last_activity_at = std::chrono::steady_clock::now();
                            break;
                        }
                    }
                    break;
                case orchestrator::DelegationEventKind::Running:
                    for (auto& s : subagents_) {
                        if (s.name == name) {
                            s.queue.reset();
                            s.last_activity_at = std::chrono::steady_clock::now();
                            break;
                        }
                    }
                    break;
                case orchestrator::DelegationEventKind::Failed: {
                    std::string log_entry = "failed task " + t;
                    if (d.reason.has_value() && !d.reason->empty()) {
                        log_entry.append(": " + *d.reason);
                    }
                    upsert(false, log_entry);
                    last_plan_poll_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
                    const bool has_r = d.reason.has_value() && !d.reason->empty();
                    if (clean_task.has_value() && has_r) {
                        messages_.push_back("[" + *clean_task + " failed: " + *d.reason + "]");
                    } else if (clean_task.has_value()) {
                        messages_.push_back("[" + *clean_task + "] failed.");
                    } else if (has_r) {
                        messages_.push_back("[" + agent_name + " failed: " + *d.reason + "]");
                    } else {
                        messages_.push_back("[" + agent_name + "] failed.");
                    }
                    if ((active_plan_task_.has_value() && clean_task.has_value() && *active_plan_task_ == *clean_task) ||
                        (!active_plan_task_.has_value() && !clean_task.has_value())) {
                        active_plan_task_.reset();
                        for (const auto& s : subagents_) {
                            if (s.is_active && s.name != name && s.task_id.has_value()) {
                                active_plan_task_ = s.task_id;
                                break;
                            }
                        }
                    }
                    std::vector<std::string> remaining;
                    for (const auto& s : subagents_) {
                        if (s.is_active && s.name != name) remaining.push_back(s.name);
                    }
                    if (!remaining.empty()) {
                        active_agent_ = remaining[0];
                        std::string joined;
                        for (std::size_t i = 0; i < remaining.size(); ++i) {
                            if (i > 0) joined.append(", ");
                            joined.append(remaining[i]);
                        }
                        status_line_ = name + " failed " + t + ". Active: " + joined;
                    } else {
                        active_agent_ = "Manager";
                        status_line_ = has_r
                            ? (name + " failed task " + t + ": " + *d.reason)
                            : (name + " failed task " + t);
                    }
                    break;
                }
            }
            break;
        }
        case EventKind::Done:
            commit_turn();
            status_line_ = "Ready";
            break;
    }

    // Drain pending non-blocking terminal events and flush.
    bool handled = false;
    while (backend_) {
        auto ev = backend_->poll_event(std::chrono::milliseconds(0));
        if (!ev.has_value()) break;
        if (auto sub = handle_terminal_event(*ev); sub.has_value()) {
            pending_submissions_.push_back(std::move(*sub));
        }
        handled = true;
    }
    if (handled || event.kind == EventKind::Done) {
        force_flush();
    } else {
        flush();
    }
}

// ── Frame rendering & presentation ──────────────────────────────────────────

bool TuiRenderer::flush(std::string* err_out) {
    if (!initialized_ || !backend_) return true;
    const auto now = std::chrono::steady_clock::now();
    if (!dirty_ && now - last_render_at_ < std::chrono::milliseconds(125)) {
        return true;
    }
    if (now - last_render_at_ < std::chrono::milliseconds(25)) {
        return true;
    }
    return force_flush(err_out);
}

bool TuiRenderer::force_flush(std::string* err_out) {
    if (!initialized_ || !backend_) return false;
    const Rect sz = backend_->size();
    Buffer buf(sz);
    std::optional<std::pair<std::uint16_t, std::uint16_t>> cursor;
    render_into(buf, &cursor);
    const bool ok = backend_->present(buf, cursor);
    if (!ok && err_out) {
        *err_out = "terminal present failed";
    }
    last_render_at_ = std::chrono::steady_clock::now();
    dirty_ = false;
    return ok;
}

void TuiRenderer::render_into(Buffer& buf,
                              std::optional<std::pair<std::uint16_t, std::uint16_t>>* cursor_out) {
    // Close an expired armed-abort confirm overlay.
    if (overlay_ == OverlayState::Confirm && confirm_action_.has_value() &&
        *confirm_action_ == ConfirmAction::Abort && !is_abort_armed()) {
        confirm_action_.reset();
        close_overlay();
    }

    poll_plan_file_if_due();
    refresh_steer_traces();

    UiView view = UiView::from_renderer(*this);
    const Rect area = buf.area();
    const PaneRects rects = compute_layout(area, view);

    if (rects.notice.has_value()) {
        buf.clear();
        const std::string text =
            "Terminal too small — Marmel needs at least " +
            std::to_string(MIN_COLS) + "x" + std::to_string(MIN_ROWS) +
            " (currently " + std::to_string(area.width) + "x" + std::to_string(area.height) +
            "). Resize to continue.";
        const Rect nr = *rects.notice;
        if (nr.width >= 2 && nr.height >= 2) {
            buf.render_box(nr, Line::styled(" Marmel ", Style{}.with_fg(Color::dark_gray())),
                           Style{}.with_fg(Color::red()));
            const Rect inner = nr.inner(1, 1);
            buf.clear_rect(inner);
            buf.render_wrapped_lines(inner, {Line::styled(text, Style{})}, 0);
        } else {
            buf.set_string(nr.x, nr.y, text, Style{});
        }
        if (cursor_out) *cursor_out = std::nullopt;
        return;
    }

    if (rects.header.has_value()) draw_header(buf, *rects.header, view);
    if (rects.transcript.has_value()) draw_transcript(buf, *rects.transcript, view);
    if (rects.plan.has_value()) draw_plan_pane(buf, *rects.plan, view);
    if (rects.workers.has_value()) draw_workers_pane(buf, *rects.workers, view);
    if (rects.input.has_value()) draw_input(buf, *rects.input, view, cursor_out);
    if (rects.status.has_value()) draw_status_bar(buf, *rects.status, view);
    if (rects.footer.has_value()) draw_footer(buf, *rects.footer, view);

    if (view.overlay != OverlayState::None && rects.body.has_value()) {
        if (view.overlay == OverlayState::Help) {
            draw_help_overlay(buf, *rects.body);
        } else {
            draw_confirm_overlay(buf, *rects.body);
        }
    }
}

// ── Component 1: Header ─────────────────────────────────────────────────────

void TuiRenderer::draw_header(Buffer& buf, Rect area, const UiView& view) const {
    if (area.is_empty()) return;
    const HeaderBudget budget = header_budget(area.width);

    struct Field {
        int drop_rank; // 0 = never, 1=val, 2=ctx, 3=elapsed, 4=mode, 5=task
        std::vector<Span> spans;
    };
    std::vector<Field> fields;

    fields.push_back({0, {Span::styled(" Marmel", Style{}.with_fg(Color::cyan()).bold())}});
    if (budget.show_mode) {
        fields.push_back({4, {Span::styled(" " + std::string(view_mode_label(view.mode)),
                                          Style{}.with_fg(Color::dark_gray()))}});
    }
    fields.push_back({0, {
        Span::raw(" "),
        Span::styled("✓", Style{}.with_fg(Color::green())),
        Span::styled(" " + view.plan.progress_label() + " ", Style{}.with_fg(Color::green())),
    }});
    if (budget.show_task && view.plan.active_task.has_value()) {
        fields.push_back({5, {
            Span::styled("▶", Style{}.with_fg(Color::yellow()).bold()),
            Span::styled(" " + *view.plan.active_task, Style{}.with_fg(Color::yellow()).bold()),
        }});
    }
    std::size_t max_val = 0;
    for (const auto& s : subagents_) max_val = std::max(max_val, s.validation_rounds);
    if (budget.show_val && max_val > 0) {
        fields.push_back({1, {Span::styled(" val " + std::to_string(max_val), Style{}.with_fg(Color::light_red()))}});
    }
    if (budget.show_ctx && orchestrator_context_tokens_ > 0) {
        std::string chip;
        if (max_context_tokens_ == 0) {
            chip = "ctx " + format_count(static_cast<std::size_t>(orchestrator_context_tokens_));
        } else {
            const std::size_t pct = static_cast<std::size_t>(
                std::min<std::uint64_t>(100, (orchestrator_context_tokens_ * 100) / max_context_tokens_));
            chip = "ctx " + std::to_string(pct) + "%";
        }
        fields.push_back({2, {Span::styled(" " + chip, Style{}.with_fg(Color::dark_gray()))}});
    }
    if (budget.show_elapsed) {
        const auto elapsed_s = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - boot_at_).count());
        fields.push_back({3, {Span::styled(" elapsed " + format_duration_human(elapsed_s),
                                           Style{}.with_fg(Color::dark_gray()))}});
    }

    auto total_w = [&]() {
        std::size_t w = 0;
        for (const auto& f : fields) w += spans_width(f.spans);
        return w;
    };
    while (total_w() > area.width) {
        int worst = 0;
        bool found = false;
        for (const auto& f : fields) {
            if (f.drop_rank > 0 && (worst == 0 || f.drop_rank < worst)) {
                worst = f.drop_rank;
                found = true;
            }
        }
        if (!found) break;
        fields.erase(std::remove_if(fields.begin(), fields.end(),
                                    [&](const Field& f) { return f.drop_rank == worst; }),
                     fields.end());
    }

    std::vector<Span> all;
    for (auto& f : fields) {
        for (auto& sp : f.spans) all.push_back(std::move(sp));
    }
    all = fit_spans(std::move(all), area.width);
    buf.render_line(area, 0, Line::from_spans(std::move(all)));
}

// ── Component 2: Transcript ─────────────────────────────────────────────────

void TuiRenderer::draw_transcript(Buffer& buf, Rect area, const UiView& view) {
    if (area.is_empty()) return;
    const bool focused = view.focused(FocusPane::Transcript);
    const Style border_style = focused ? Style{}.with_fg(Color::cyan()) : Style{}.with_fg(Color::dark_gray());

    const Rect inner = area.inner(1, 1);
    std::vector<Line> lines;
    for (const auto& msg : messages_) {
        auto rendered = render_message_lines(msg, show_thought_);
        lines.insert(lines.end(), rendered.begin(), rendered.end());
    }
    if (show_thought_ && !current_thought_.empty()) {
        for (std::string_view raw : split_lines_view(current_thought_)) {
            if (is_think_tag_line(raw)) continue;
            const std::string exp = expand_tabs(raw);
            if (is_think_tag_line(exp)) continue;
            const std::string stripped = (exp.find("<think") != std::string::npos || exp.find("<thought") != std::string::npos)
                ? strip_think_tags(exp)
                : exp;
            const std::string cleaned = (stripped.find('\\') != std::string::npos || stripped.find('$') != std::string::npos)
                ? format_terminal_math(stripped)
                : stripped;
            if (text_util::trim(cleaned).empty() && !text_util::trim(raw).empty()) continue;
            lines.push_back(Line::styled(cleaned, thought_style()));
        }
    }
    if (!current_content_.empty()) {
        if (current_content_.find("```") != std::string::npos) {
            auto md = render_markdown_lines(strip_think_tags(current_content_));
            lines.insert(lines.end(), md.begin(), md.end());
        } else {
            for (std::string_view raw : split_lines_view(current_content_)) {
                if (is_think_tag_line(raw)) continue;
                const std::string exp = expand_tabs(raw);
                if (is_think_tag_line(exp)) continue;
                const std::string stripped = (exp.find("<think") != std::string::npos || exp.find("<thought") != std::string::npos)
                    ? strip_think_tags(exp)
                    : exp;
                const std::string cleaned = (stripped.find('\\') != std::string::npos || stripped.find('$') != std::string::npos)
                    ? format_terminal_math(stripped)
                    : stripped;
                if (text_util::trim(cleaned).empty() && !text_util::trim(raw).empty()) continue;
                if (cleaned.find('\x1b') != std::string::npos) {
                    auto ansi = parse_ansi_lines(cleaned);
                    lines.insert(lines.end(), ansi.begin(), ansi.end());
                } else {
                    lines.push_back(Line::styled(cleaned, Style{}));
                }
            }
        }
    }
    if (!steer_sentence_buffer_.empty()) {
        const bool already = !messages_.empty() && messages_.back().starts_with("Marmennill: ");
        const std::string text = (already ? "" : "Marmennill: ") + steer_sentence_buffer_;
        for (std::string_view l : split_lines_view(text)) {
            lines.push_back(Line::styled(expand_tabs(l), Style{}.with_fg(Color::light_yellow()).bold()));
        }
    }
    lines = verdict_mark_lines(std::move(lines));
    lines = steer_mark_lines(std::move(lines));

    const std::size_t height = inner.height;
    std::size_t width = inner.width;
    std::size_t total = 0;
    std::size_t max_scroll = 0;
    std::size_t offset = 0;
    std::size_t unseen = 0;
    bool scrollbar = false;

    if (!inner.is_empty()) {
        const bool sb_needed = lines.size() > height && width > 1;
        const std::size_t cand_w = sb_needed ? (width - 1) : width;
        total = count_wrapped_rendered_lines(lines, cand_w);
        scrollbar = total > height && width > 1;
        if (scrollbar && !sb_needed) {
            width = inner.width - 1;
            total = count_wrapped_rendered_lines(lines, width);
        } else {
            width = cand_w;
        }
        max_scroll = total > height ? (total - height) : 0;
        const std::size_t raw_off = follow_ ? max_scroll : std::min<std::size_t>(chat_scroll_, max_scroll);
        offset = raw_off;
        if (follow_) {
            unseen = 0;
            unread_since_unfollow_ = 0;
        } else {
            const std::size_t below = max_scroll - offset;
            unseen = std::max(below, unread_since_unfollow_);
        }
        chat_scroll_ = static_cast<std::uint16_t>(std::min<std::size_t>(offset, 65535));
        last_chat_max_scroll_ = static_cast<std::uint16_t>(std::min<std::size_t>(max_scroll, 65535));
    }

    if (!inner.is_empty()) {
        if (lines.empty()) {
            buf.render_wrapped_lines(inner,
                {Line::styled("No output yet. Type an instruction and press Enter (? for keys).",
                              Style{}.with_fg(Color::gray()))}, 0);
        } else {
            Rect text_rect = inner;
            text_rect.width = static_cast<std::uint16_t>(width);
            buf.render_wrapped_lines(text_rect, lines, static_cast<std::uint16_t>(offset));
        }
    }

    // Bottom chips
    std::vector<Span> chips;
    chips.push_back(Span::raw(" "));
    if (follow_) {
        chips.push_back(Span::styled(" " + std::string(theme::FOCUS_BADGE) + " LIVE ",
                                     Style{}.with_fg(Color::light_blue())));
    } else if (unseen > 0) {
        chips.push_back(Span::styled(" ↓ " + std::to_string(unseen) + " new ",
                                     Style{}.with_fg(Color::light_cyan())));
    } else {
        chips.push_back(Span::styled(" ↓ follow off ", Style{}.with_fg(Color::gray())));
    }
    if (max_scroll > 0) {
        chips.push_back(Span::styled(" scroll " + std::to_string(offset) + "/" + std::to_string(max_scroll) + " ",
                                     Style{}.with_fg(Color::dark_gray())));
    }
    chips = fit_spans(std::move(chips), static_cast<std::uint16_t>(area.width > 2 ? area.width - 2 : 0));

    // Render border and place bottom chips on bottom border row (y1).
    const Line empty_title = focused
        ? Line::styled(" Transcript " + std::string(theme::FOCUS_BADGE) + " ", Style{}.with_fg(Color::cyan()))
        : Line::styled(" Transcript ", Style{}.with_fg(Color::dark_gray()));
    buf.render_box(area, empty_title, border_style);
    // Place chips on bottom border row starting at x0 + 1.
    if (area.width > 2) {
        std::uint16_t cx = static_cast<std::uint16_t>(area.x + 1);
        const std::uint16_t max_x = static_cast<std::uint16_t>(area.right() - 1);
        for (const auto& sp : chips) {
            if (cx >= max_x) break;
            const std::uint16_t rem = static_cast<std::uint16_t>(max_x - cx);
            const std::uint16_t w = buf.set_stringn(cx, static_cast<std::uint16_t>(area.bottom() - 1), sp.content, rem, sp.style);
            cx = static_cast<std::uint16_t>(cx + w);
        }
    }
}

// ── Component 3: Plan Pane ──────────────────────────────────────────────────

void TuiRenderer::draw_plan_pane(Buffer& buf, Rect area, const UiView& view) {
    if (area.is_empty()) return;
    const bool focused = view.focused(FocusPane::Plan);
    const Style border_style = focused ? Style{}.with_fg(Color::cyan()) : Style{}.with_fg(Color::dark_gray());

    const Rect inner = area.inner(1, 1);
    std::size_t width = std::max<std::size_t>(inner.width, 1);
    const std::size_t height = inner.height;
    const std::size_t total = wrapped_lines(plan_content_, width);
    std::uint16_t max_scroll = static_cast<std::uint16_t>(
        std::min<std::size_t>(total > height ? total - height : 0, 65535));
    Rect text_rect = inner;
    if (max_scroll > 0 && inner.width > 1) {
        text_rect.width = static_cast<std::uint16_t>(inner.width - 1);
        width = text_rect.width;
        const std::size_t total_adj = wrapped_lines(plan_content_, width);
        max_scroll = static_cast<std::uint16_t>(
            std::min<std::size_t>(total_adj > height ? total_adj - height : 0, 65535));
    }

    // Gather active tasks
    std::vector<std::string> active_tasks;
    auto add_task = [&](std::string_view tid) {
        const std::string_view clean = clean_task_id(tid);
        if (clean.empty()) return;
        for (const auto& existing : active_tasks) {
            if (text_util::eq_ignore_ascii_case(existing, clean)) return;
        }
        active_tasks.emplace_back(clean);
    };
    for (const auto& s : subagents_) {
        if (!s.is_active) continue;
        if (s.task_id.has_value()) add_task(*s.task_id);
        else {
            const std::size_t pos = s.name.find("-t-");
            if (pos != std::string::npos) add_task(std::string_view(s.name).substr(pos + 1));
        }
    }
    if (active_plan_task_.has_value()) add_task(*active_plan_task_);

    std::uint16_t scroll = 0;
    if (plan_auto_scroll_) {
        std::optional<std::size_t> desired;
        if (active_plan_task_.has_value()) {
            desired = visual_line_offset_of_task(plan_content_, *active_plan_task_, width);
        }
        if (!desired.has_value()) {
            desired = visual_line_offset_of_first_pending(plan_content_, width);
        }
        if (desired.has_value()) {
            scroll = static_cast<std::uint16_t>(std::max<std::size_t>(*desired, 1) - 1);
        } else {
            scroll = max_scroll;
        }
        scroll = std::min(scroll, max_scroll);
    } else {
        scroll = std::min(plan_scroll_, max_scroll);
    }
    plan_scroll_ = scroll;
    last_plan_max_scroll_ = max_scroll;

    if (!inner.is_empty()) {
        std::vector<Line> body_lines;
        for (std::string_view raw : split_lines_view(plan_content_)) {
            const std::string line = expand_tabs(raw);
            Style st;
            if (line.starts_with("# ") || line.starts_with("## ")) {
                st = Style{}.with_fg(Color::gray()).bold();
            } else {
                bool is_active_task = false;
                for (const auto& tid : active_tasks) {
                    if (line_matches_task_id(line, tid) &&
                        (line.find("[ ]") != std::string::npos || line.find("( )") != std::string::npos)) {
                        is_active_task = true;
                        break;
                    }
                }
                if (is_active_task) st = Style{}.with_fg(Color::yellow()).bold();
                else if (line.find("[x]") != std::string::npos || line.find("[X]") != std::string::npos) {
                    st = Style{}.with_fg(Color::green());
                } else if (line.find("[ ]") != std::string::npos) {
                    st = Style{}.with_fg(Color::light_blue());
                } else {
                    st = Style{};
                }
            }
            body_lines.push_back(Line::styled(line, st));
        }
        buf.render_wrapped_lines(text_rect, body_lines, scroll);
    }

    // Border & titles
    const Line left_title = focused
        ? Line::styled(" " + std::string(focus_pane_label(FocusPane::Plan)) + " " +
                           std::string(theme::FOCUS_BADGE) + " ",
                       Style{}.with_fg(Color::cyan()))
        : Line::styled(" " + std::string(focus_pane_label(FocusPane::Plan)) + " ",
                       Style{}.with_fg(Color::dark_gray()));

    const std::size_t right_budget =
        (area.width > 2)
            ? std::max<std::size_t>(0, static_cast<std::size_t>(area.width - 2) - (left_title.width() + 1))
            : 0;
    std::vector<Span> counter;
    if (!view.plan.active_task.has_value()) {
        const bool finished = view.plan.has_tasks() && view.plan.done == view.plan.total;
        const GlyphInfo g = finished ? glyph_done() : glyph_pending();
        counter.push_back(Span::styled(std::string(g.symbol), g.style));
        counter.push_back(Span::raw(" "));
    }
    counter.push_back(Span::styled(view.plan.progress_label() + " ", Style{}.with_fg(Color::green())));
    if (view.plan.active_task.has_value()) {
        counter.push_back(Span::styled("▶", Style{}.with_fg(Color::yellow()).bold()));
        counter.push_back(Span::styled(" " + *view.plan.active_task + " ", Style{}.with_fg(Color::yellow()).bold()));
    }
    counter = fit_spans(std::move(counter), static_cast<std::uint16_t>(std::min<std::size_t>(right_budget, 65535)));

    buf.render_box(area, left_title, border_style, counter.empty() ? std::nullopt : std::optional(Line::from_spans(std::move(counter))));

    // Bottom state line
    std::vector<Span> state_sp;
    state_sp.push_back(Span::raw(" "));
    if (view.plan.has_tasks()) {
        state_sp.push_back(Span::styled("✓", Style{}.with_fg(Color::green())));
        state_sp.push_back(Span::styled(" " + std::to_string(view.plan.done) + " done ", Style{}.with_fg(Color::green())));
        state_sp.push_back(Span::styled("⧗", Style{}.with_fg(Color::light_blue())));
        state_sp.push_back(Span::styled(" " + std::to_string(view.plan.pending()) + " open ", Style{}.with_fg(Color::light_blue())));
        if (view.plan.active_task.has_value()) {
            state_sp.push_back(Span::styled("▶", Style{}.with_fg(Color::yellow()).bold()));
            state_sp.push_back(Span::styled(" in flight ", Style{}.with_fg(Color::yellow()).bold()));
        }
    } else {
        state_sp.push_back(Span::styled(" no tasks in plan ", Style{}.with_fg(Color::gray())));
    }
    if (scroll > 0) {
        state_sp.push_back(Span::styled(" scroll " + std::to_string(scroll) + " ", Style{}.with_fg(Color::dark_gray())));
    }
    state_sp = fit_spans(std::move(state_sp), static_cast<std::uint16_t>(area.width > 2 ? area.width - 2 : 0));
    const std::uint16_t y1 = static_cast<std::uint16_t>(area.bottom() - 1);
    std::uint16_t cx = static_cast<std::uint16_t>(area.x + 1);
    const std::uint16_t max_x = static_cast<std::uint16_t>(area.right() - 1);
    for (const auto& sp : state_sp) {
        if (cx >= max_x) break;
        const std::uint16_t rem = static_cast<std::uint16_t>(max_x - cx);
        cx = static_cast<std::uint16_t>(cx + buf.set_stringn(cx, y1, sp.content, rem, sp.style));
    }
}

// ── Component 4: Workers Pane ───────────────────────────────────────────────

void TuiRenderer::draw_workers_pane(Buffer& buf, Rect area, const UiView& view) {
    if (area.is_empty()) return;
    const bool focused = view.focused(FocusPane::Workers);
    const Style border_style = focused ? Style{}.with_fg(Color::cyan()) : Style{}.with_fg(Color::dark_gray());
    const Rect inner = area.inner(1, 1);

    if (!inner.is_empty()) {
        buf.clear_rect(inner);
    }

    bool detail_present = false;
    std::size_t detail_scroll = 0;
    std::size_t detail_max = 0;
    std::uint16_t roster_scroll = 0;

    if (subagents_.empty()) {
        if (!inner.is_empty()) {
            buf.render_wrapped_lines(inner,
                {Line::styled("No specialist launched yet.", Style{}.with_fg(Color::gray()))}, 0);
        }
    } else if (!inner.is_empty()) {
        const std::size_t selected = std::min(selected_subagent_idx_, subagents_.size() - 1);
        const bool can_split = workers_detail_present(area.width) && inner.height >= 7;
        Rect roster_rect = inner;
        Rect detail_rect{inner.x, inner.y, 0, 0};
        if (can_split) {
            const auto parts = split_vertical(inner, {Constraint::min(4), Constraint::min(3)});
            roster_rect = parts[0];
            detail_rect = parts[1];
        }

        // Roster bounds
        std::size_t lower = 0, upper = 0;
        roster_window_lower_upper(subagents_.size(), selected, roster_rect.height, lower, upper);
        const std::size_t clamped_roster_scroll =
            std::clamp<std::size_t>(subagent_list_scroll_, lower, upper);
        roster_scroll = static_cast<std::uint16_t>(clamped_roster_scroll);
        subagent_list_scroll_ = roster_scroll;

        // Draw roster
        if (!roster_rect.is_empty()) {
            std::vector<Line> roster_lines;
            for (std::size_t i = 0; i < subagents_.size(); ++i) {
                std::vector<Span> spans;
                if (i == selected) {
                    spans.push_back(Span::styled(" > ", Style{}.with_fg(Color::white()).bold()));
                } else {
                    spans.push_back(Span::styled("   ", Style{}.with_fg(Color::dark_gray())));
                }
                auto rspans = worker_row_spans(subagents_[i]);
                spans.insert(spans.end(), rspans.begin(), rspans.end());
                spans = fit_spans(std::move(spans), roster_rect.width);
                roster_lines.push_back(Line::from_spans(std::move(spans)));
            }
            std::uint16_t row = 0;
            for (std::size_t i = clamped_roster_scroll; i < roster_lines.size() && row < roster_rect.height; ++i, ++row) {
                buf.render_line(roster_rect, row, roster_lines[i]);
            }
        }

        // Draw detail
        if (!detail_rect.is_empty() && detail_rect.height >= 2) {
            detail_present = true;
            // Top separator line
            for (std::uint16_t x = detail_rect.x; x < detail_rect.right(); ++x) {
                buf.set_string(x, detail_rect.y, "─", Style{}.with_fg(Color::dark_gray()));
            }
            const Rect body{detail_rect.x, static_cast<std::uint16_t>(detail_rect.y + 1),
                            detail_rect.width, static_cast<std::uint16_t>(detail_rect.height - 1)};
            const auto& row = subagents_[selected];
            std::vector<Line> dlines;
            dlines.push_back(Line::from_spans(fit_spans(worker_row_spans(row), body.width)));
            auto section_hdr = [&](std::string_view title) {
                dlines.push_back(Line::styled(std::string(title), Style{}.with_fg(Color::gray()).bold()));
            };
            if (row.latest_validator_feedback.has_value() && !text_util::trim(*row.latest_validator_feedback).empty()) {
                section_hdr("[Validator]");
                for (std::string_view l : split_lines_view(*row.latest_validator_feedback)) {
                    dlines.push_back(Line::styled(" " + std::string(l), Style{}));
                }
            }
            if (!row.thinking.empty()) {
                section_hdr("[Thinking]");
                if (show_thought_) {
                    const std::size_t toks = (text_util::utf8_char_count(row.thinking) + 3) / 4;
                    std::size_t role_budget = default_thinking_budget_;
                    if (!thinking_budgets_.empty()) {
                        const std::string lower_name = text_util::to_ascii_lower(row.name);
                        if (auto it = thinking_budgets_.find(lower_name);
                            it != thinking_budgets_.end()) {
                            role_budget = it->second;
                        } else {
                            const auto dash = lower_name.find('-');
                            const std::string prefix =
                                dash != std::string::npos ? lower_name.substr(0, dash) : lower_name;
                            if (auto it2 = thinking_budgets_.find(prefix);
                                it2 != thinking_budgets_.end()) {
                                role_budget = it2->second;
                            }
                        }
                    }
                    const std::string hdr = " ~" + format_count(toks) + " tokens of " +
                        format_count(role_budget) + " budget:";
                    dlines.push_back(Line::styled(hdr, Style{}.with_fg(Color::dark_gray())));
                    for (std::string_view l : split_lines_view(row.thinking)) {
                        dlines.push_back(Line::styled(" " + strip_think_tags(l), thought_style()));
                    }
                } else {
                    dlines.push_back(Line::styled(
                        " " + std::to_string(text_util::utf8_char_count(row.thinking)) + " chars — hidden (Ctrl+T)",
                        Style{}.with_fg(Color::dark_gray())));
                }
            }
            if (!row.content.empty()) {
                section_hdr("[Output]");
                if (row.content.find("```") != std::string::npos) {
                    auto md = render_markdown_lines(row.content);
                    dlines.insert(dlines.end(), md.begin(), md.end());
                } else {
                    for (std::string_view l : split_lines_view(row.content)) {
                        if (l.find('\x1b') != std::string_view::npos) {
                            auto ansi = parse_ansi_lines(l);
                            dlines.insert(dlines.end(), ansi.begin(), ansi.end());
                        } else {
                            dlines.push_back(Line::styled(format_terminal_math(l), Style{}));
                        }
                    }
                }
            }
            if (!row.logs.empty()) {
                section_hdr("[Logs]");
                for (const auto& log : row.logs) {
                    if (log.find('\x1b') != std::string::npos) {
                        auto parsed = parse_ansi_lines(log);
                        for (auto& pl : parsed) {
                            pl.spans.insert(pl.spans.begin(), Span::raw("- "));
                            dlines.push_back(std::move(pl));
                        }
                    } else {
                        dlines.push_back(Line::styled("- " + log, Style{}.with_fg(Color::dark_gray())));
                    }
                }
            }
            if (dlines.size() <= 1) {
                dlines.push_back(Line::styled("Nothing streamed yet for " + role_label_for(row) + ".",
                                              Style{}.with_fg(Color::gray())));
            }
            dlines = verdict_mark_lines(std::move(dlines));

            const std::size_t total = count_wrapped_rendered_lines(dlines, body.width);
            detail_max = total > body.height ? (total - body.height) : 0;
            detail_scroll = subagent_autoscroll_ ? detail_max : std::min<std::size_t>(subagent_scroll_, detail_max);
            subagent_scroll_ = static_cast<std::uint16_t>(std::min<std::size_t>(detail_scroll, 65535));
            last_subagent_max_scroll_ = static_cast<std::uint16_t>(std::min<std::size_t>(detail_max, 65535));
            buf.render_wrapped_lines(body, dlines, static_cast<std::uint16_t>(detail_scroll));
        }
    }

    // Border & titles
    const Line left_title = focused
        ? Line::styled(" Workers " + std::string(theme::FOCUS_BADGE) + " ", Style{}.with_fg(Color::cyan()))
        : Line::styled(" Workers ", Style{}.with_fg(Color::dark_gray()));
    buf.render_box(area, left_title, border_style);

    // Bottom tally chips
    std::size_t running = 0, paused = 0, queued = 0, done = 0, failed = 0;
    for (const auto& row : subagents_) {
        const GlyphInfo g = worker_glyph(row);
        if (g.symbol == "▶") ++running;
        else if (g.symbol == "⏸") ++paused;
        else if (g.symbol == "⧗") ++queued;
        else if (g.symbol == "✗") ++failed;
        else ++done;
    }
    std::vector<Span> chips;
    chips.push_back(Span::raw(" "));
    chips.push_back(Span::styled("▶ running " + std::to_string(running) + " ", Style{}.with_fg(Color::yellow()).bold()));
    chips.push_back(Span::styled("⏸ paused " + std::to_string(paused) + " ", Style{}.with_fg(Color::gray())));
    chips.push_back(Span::styled("⧗ queued " + std::to_string(queued) + " ", Style{}.with_fg(Color::light_blue())));
    chips.push_back(Span::styled("✓ done " + std::to_string(done) + " ", Style{}.with_fg(Color::green())));
    if (failed > 0) {
        chips.push_back(Span::styled("✗ failed " + std::to_string(failed) + " ", Style{}.with_fg(Color::red()).bold()));
    }
    const std::size_t pos = subagents_.empty() ? 0 : (std::min(selected_subagent_idx_, subagents_.size() - 1) + 1);
    chips.push_back(Span::styled(" " + std::to_string(pos) + "/" + std::to_string(subagents_.size()) + " ",
                                 Style{}.with_fg(Color::dark_gray())));
    if (detail_present) {
        chips.push_back(Span::styled(" detail " + std::to_string(detail_scroll) + "/" + std::to_string(detail_max) + " ",
                                     Style{}.with_fg(Color::dark_gray())));
    } else if (workers_detail_present(area.width)) {
        chips.push_back(Span::styled(" detail too short ", Style{}.with_fg(Color::dark_gray())));
    } else {
        chips.push_back(Span::styled(" detail hidden ", Style{}.with_fg(Color::dark_gray())));
    }
    chips = fit_spans(std::move(chips), static_cast<std::uint16_t>(area.width > 2 ? area.width - 2 : 0));
    const std::uint16_t y1 = static_cast<std::uint16_t>(area.bottom() - 1);
    std::uint16_t cx = static_cast<std::uint16_t>(area.x + 1);
    const std::uint16_t max_x = static_cast<std::uint16_t>(area.right() - 1);
    for (const auto& sp : chips) {
        if (cx >= max_x) break;
        const std::uint16_t rem = static_cast<std::uint16_t>(max_x - cx);
        cx = static_cast<std::uint16_t>(cx + buf.set_stringn(cx, y1, sp.content, rem, sp.style));
    }
}

// ── Component 5: Input / Composer ───────────────────────────────────────────

void TuiRenderer::draw_input(Buffer& buf, Rect area, const UiView& view,
                             std::optional<std::pair<std::uint16_t, std::uint16_t>>* cursor_out) const {
    if (area.is_empty()) return;
    const bool focused = view.focused(FocusPane::Input);
    const bool active = view.composer_active();
    const bool armed = view.abort_armed;

    const Style border_style = armed
        ? Style{}.with_fg(Color::red())
        : ((focused || active) ? Style{}.with_fg(Color::cyan()) : Style{}.with_fg(Color::dark_gray()));

    const std::string buffer = composer_.text();

    // Body: draw visible lines around cursor row.
    const Rect inner = area.inner(1, 1);
    if (!inner.is_empty()) {
        buf.clear_rect(inner);
        const auto& lines = composer_.lines();
        const auto [crow, ccol] = composer_.cursor_row_col();
        const std::size_t visible = inner.height;
        std::size_t start_row = 0;
        if (crow >= visible) {
            start_row = crow - visible + 1;
        }
        std::uint16_t draw_y = 0;
        for (std::size_t r = start_row; r < lines.size() && draw_y < inner.height; ++r, ++draw_y) {
            const std::string exp = expand_tabs(lines[r]);
            buf.set_string(inner.x, static_cast<std::uint16_t>(inner.y + draw_y), exp, Style{});
        }
        if (cursor_out) {
            // Compute display column of cursor in expanded line.
            const std::string& orig = lines[crow];
            std::size_t disp_col = 0;
            const std::size_t limit = std::min(ccol, orig.size());
            for (std::size_t i = 0; i < limit; ++i) {
                if (orig[i] == '\t') disp_col += 4;
                else if ((static_cast<unsigned char>(orig[i]) & 0xC0u) != 0x80u) ++disp_col;
            }
            const std::size_t rel_row = crow - start_row;
            const std::uint16_t cx = static_cast<std::uint16_t>(
                std::min<std::size_t>(inner.x + disp_col, inner.right() > 0 ? inner.right() - 1 : inner.x));
            const std::uint16_t cy = static_cast<std::uint16_t>(
                std::min<std::size_t>(inner.y + rel_row, inner.bottom() > 0 ? inner.bottom() - 1 : inner.y));
            *cursor_out = std::make_pair(cx, cy);
        }
    }

    // Top title & ghost suggestion
    static constexpr std::string_view KEY_HINT = "Enter send, Alt/Shift+Enter newline, Ctrl+Z undo";
    const std::string full_title = std::string(focus_pane_label(FocusPane::Input)) + " (" + std::string(KEY_HINT) + ")";
    const std::string short_title(focus_pane_label(FocusPane::Input));
    const std::size_t badge_w = focused ? 4 : 2;
    const auto sugg = suggestion_row(buffer);
    const std::uint16_t budget = static_cast<std::uint16_t>(area.width > 2 ? area.width - 2 : 0);

    std::string chosen_title = full_title;
    std::size_t left_width = full_title.size() + badge_w;
    if (sugg.has_value()) {
        const std::size_t row_w = text_util::utf8_char_count(*sugg) + 2;
        if (budget <= left_width + row_w) {
            chosen_title = short_title;
            left_width = short_title.size() + badge_w;
        }
    }

    const Line left_title = focused
        ? Line::styled(" " + chosen_title + " " + std::string(theme::FOCUS_BADGE) + " ",
                       Style{}.with_fg(Color::cyan()))
        : Line::styled(" " + chosen_title + " ", Style{}.with_fg(Color::dark_gray()));

    std::optional<Line> right_title;
    if (sugg.has_value() && budget > left_width + 1) {
        const std::uint16_t rbudget = static_cast<std::uint16_t>(budget - left_width - 1);
        auto fit = fit_spans({Span::styled(" " + *sugg + " ", Style{}.with_fg(Color::white()).with_bg(Color::dark_gray()))}, rbudget);
        if (!fit.empty()) right_title = Line::from_spans(std::move(fit));
    }

    buf.render_box(area, left_title, border_style, right_title);

    // Bottom border chips: command mode -> history -> draft indicator -> +hidden
    std::vector<Span> chips;
    if (const auto ctok = command_token(buffer); ctok.has_value()) {
        chips.push_back(Span::styled(" command " + *ctok + " ", Style{}.with_fg(Color::yellow()).bold()));
    }
    if (history_index_.has_value() && !history_.empty() && *history_index_ < history_.size()) {
        chips.push_back(Span::styled(
            " history " + std::to_string(*history_index_ + 1) + "/" + std::to_string(history_.size()) + " ",
            Style{}.with_fg(Color::white()).with_bg(Color::dark_gray())));
    }
    const std::size_t char_count = text_util::utf8_char_count(buffer);
    const std::size_t line_count = composer_.lines().size();
    if (line_count > 1 || char_count > 80) {
        std::string ind = "lines " + std::to_string(line_count);
        if (char_count > 80) ind.append(" · chars " + std::to_string(char_count));
        chips.push_back(Span::styled(" " + ind + " ", Style{}.with_fg(Color::dark_gray())));
    }
    const std::size_t vis_lines = area.height > 2 ? static_cast<std::size_t>(area.height - 2) : 0;
    if (line_count > vis_lines) {
        chips.push_back(Span::styled(" +" + std::to_string(line_count - vis_lines) + " ",
                                     Style{}.with_fg(Color::light_cyan())));
    }
    if (!chips.empty()) {
        chips = fit_spans(std::move(chips), budget);
        const std::uint16_t y1 = static_cast<std::uint16_t>(area.bottom() - 1);
        std::uint16_t cx = static_cast<std::uint16_t>(area.x + 1);
        const std::uint16_t max_x = static_cast<std::uint16_t>(area.right() - 1);
        for (const auto& sp : chips) {
            if (cx >= max_x) break;
            const std::uint16_t rem = static_cast<std::uint16_t>(max_x - cx);
            cx = static_cast<std::uint16_t>(cx + buf.set_stringn(cx, y1, sp.content, rem, sp.style));
        }
    }
}

// ── Component 6: Status Bar ─────────────────────────────────────────────────

void TuiRenderer::draw_status_bar(Buffer& buf, Rect area, const UiView& view) const {
    if (area.is_empty()) return;
    const Style band = Style{}.with_bg(Color::dark_gray());
    const Style chip_neutral = Style{}.with_fg(Color::white()).with_bg(Color::dark_gray());
    const Style chip_muted = Style{}.with_fg(Color::gray()).with_bg(Color::dark_gray());
    const Style chip_value = Style{}.with_fg(Color::white()).with_bg(Color::dark_gray()).bold();

    auto paint_row = [&](Rect r, std::vector<Span> spans) {
        if (r.width == 0 || r.height == 0) return;
        buf.clear_rect(r, band);
        spans = fit_spans(std::move(spans), r.width);
        const std::size_t free_w = r.width > spans_width(spans) ? (r.width - spans_width(spans)) : 0;
        if (free_w > 0) {
            spans.push_back(Span::styled(std::string(free_w, ' '), band));
        }
        buf.render_line(r, 0, Line::from_spans(std::move(spans)));
    };

    auto armed_spans = [&]() {
        return std::vector<Span>{
            Span::styled("✗", Style{}.with_fg(Color::red()).bold()),
            Span::styled(" abort armed — Esc again ", Style{}.with_fg(Color::red()).bold()),
        };
    };

    std::size_t active_cnt = 0, paused_cnt = 0, queued_cnt = 0;
    std::vector<std::string> active_names;
    for (const auto& w : subagents_) {
        if (w.is_active) { ++active_cnt; active_names.push_back(w.name); }
        if (w.paused) ++paused_cnt;
        if (w.queue.has_value()) ++queued_cnt;
    }
    std::size_t max_val = 0;
    for (const auto& w : subagents_) max_val = std::max(max_val, w.validation_rounds);

    auto build_metrics = [&](bool prompt_first) {
        std::vector<Span> spans;
        if (prompt_first && view.abort_armed) {
            auto p = armed_spans();
            spans.insert(spans.end(), p.begin(), p.end());
        }
        spans.push_back(Span::styled(" Tokens ", chip_neutral));
        spans.push_back(Span::styled(" " + format_count(static_cast<std::size_t>(tokens_in_)) + " in / " +
                                     format_count(static_cast<std::size_t>(tokens_out_)) + " out", chip_value));
        spans.push_back(Span::styled(" | ", chip_muted));
        spans.push_back(Span::styled(std::to_string(active_cnt) + "a", chip_neutral));
        if (max_context_tokens_ > 0 && orchestrator_context_tokens_ > 0) {
            const std::size_t pct = static_cast<std::size_t>(
                std::min<std::uint64_t>(100, (orchestrator_context_tokens_ * 100) / max_context_tokens_));
            spans.push_back(Span::styled(" | ", chip_muted));
            spans.push_back(Span::styled("ctx " + std::to_string(pct) + "%", chip_muted));
        }
        if (paused_cnt > 0) {
            spans.push_back(Span::styled(" | ", chip_muted));
            spans.push_back(Span::styled(std::to_string(paused_cnt) + "p", chip_neutral));
        }
        if (queued_cnt > 0) {
            spans.push_back(Span::styled(" | ", chip_muted));
            spans.push_back(Span::styled(std::to_string(queued_cnt) + "q", chip_neutral));
        }
        if (max_val > 0) {
            spans.push_back(Span::styled(" | ", chip_muted));
            spans.push_back(Span::styled("val " + std::to_string(max_val), Style{}.with_fg(Color::light_red())));
        }
        if (!active_names.empty()) {
            spans.push_back(Span::styled(" | ", chip_muted));
            for (std::size_t i = 0; i < active_names.size(); ++i) {
                if (i > 0) spans.push_back(Span::styled(", " + active_names[i], chip_muted));
                else spans.push_back(Span::styled(active_names[i], chip_muted));
            }
            if (is_animating()) {
                spans.push_back(Span::styled(" " + std::string(1, current_spinner()), chip_value));
            }
        } else if (!text_util::trim(status_line_).empty() && status_line_ != "Ready") {
            spans.push_back(Span::styled(" | ", chip_muted));
            spans.push_back(Span::styled(status_line_, chip_muted));
            if (is_animating()) {
                spans.push_back(Span::styled(" " + std::string(1, current_spinner()), chip_value));
            }
        } else if (is_animating()) {
            spans.push_back(Span::styled(" | ", chip_muted));
            spans.push_back(Span::styled(std::string(1, current_spinner()), chip_value));
        }
        return spans;
    };

    auto build_chips = [&](bool prompt_first) {
        std::vector<Span> spans;
        auto presence = [](bool vis, bool present) -> const char* {
            if (present) return "on";
            if (vis) return "narrow";
            return "off";
        };
        spans.push_back(Span::styled(" plan:" + std::string(presence(view.plan_visible, view.plan_visible)) + " ", chip_neutral));
        spans.push_back(Span::styled(" workers:" + std::string(presence(view.workers_visible, view.workers_visible)) + " ", chip_neutral));
        spans.push_back(Span::styled(" think:" + std::string(view.show_thought ? "on" : "off") + " ", chip_neutral));
        std::size_t queued_steers = 0;
        for (const auto& st : steer_traces_) {
            if (st.stage == SteerStage::Queued) ++queued_steers;
        }
        if (queued_steers > 0) {
            spans.push_back(Span::styled("⧗", Style{}.with_fg(Color::light_blue())));
            spans.push_back(Span::styled(" " + std::to_string(queued_steers) + " steers ", chip_neutral));
        }
        if (mcp_state_.has_value()) {
            switch (mcp_state_->kind) {
                case McpStateKind::Starting:
                    spans.push_back(Span::styled(
                        " MCP: starting " + std::to_string(mcp_state_->configured) + " server(s)" +
                            std::string(theme::ELLIPSIS) + " ",
                        Style{}.with_fg(Color::yellow()).bold()));
                    break;
                case McpStateKind::Settled:
                    spans.push_back(Span::styled(
                        " MCP: " + std::to_string(mcp_state_->up) + "/" + std::to_string(mcp_state_->configured) + " up ",
                        chip_neutral));
                    break;
                case McpStateKind::Failed: {
                    spans.push_back(Span::styled(" MCP: failed ", Style{}.with_fg(Color::red()).bold()));
                    std::string head = mcp_state_->reason;
                    const std::size_t semi = head.find("; ");
                    if (semi != std::string::npos) head.resize(semi);
                    spans.push_back(Span::styled(head, chip_muted));
                    break;
                }
            }
        }
        if (!prompt_first && view.abort_armed) {
            auto p = armed_spans();
            spans.insert(spans.end(), p.begin(), p.end());
        }
        return spans;
    };

    if (area.height == 1) {
        paint_row(area, build_metrics(true));
        return;
    }
    const Rect row1{area.x, area.y, area.width, 1};
    const Rect row2{area.x, static_cast<std::uint16_t>(area.y + 1), area.width, 1};
    paint_row(row1, build_metrics(false));
    paint_row(row2, build_chips(false));
}

// ── Component 7: Footer legend ──────────────────────────────────────────────

void TuiRenderer::draw_footer(Buffer& buf, Rect area, const UiView& view) const {
    (void)view;
    if (area.is_empty()) return;
    const bool compact = compact_legend(buf.area().width);
    const std::string text = footer_legend_text(compact);
    auto fitted = fit_spans({Span::styled(text, Style{}.with_fg(Color::gray()))}, area.width);
    buf.render_line(area, 0, Line::from_spans(std::move(fitted)));
}

// ── Overlays ────────────────────────────────────────────────────────────────

namespace {

Rect centered_overlay_rect(Rect area, const std::vector<std::string>& lines) {
    std::size_t widest = 0;
    for (const auto& l : lines) widest = std::max(widest, display_width(l));
    const std::uint16_t pct_w = static_cast<std::uint16_t>((static_cast<std::size_t>(area.width) * 80) / 100);
    const std::uint16_t pct_h = static_cast<std::uint16_t>((static_cast<std::size_t>(area.height) * 80) / 100);
    const std::uint16_t width = static_cast<std::uint16_t>(
        std::min<std::size_t>({widest + 2, std::max<std::size_t>(pct_w, 3), static_cast<std::size_t>(area.width)}));
    const std::uint16_t height = static_cast<std::uint16_t>(
        std::min<std::size_t>({lines.size() + 2, std::max<std::size_t>(pct_h, 3), static_cast<std::size_t>(area.height)}));
    return Rect{
        static_cast<std::uint16_t>(area.x + (area.width - width) / 2),
        static_cast<std::uint16_t>(area.y + (area.height - height) / 2),
        width,
        height,
    };
}

} // namespace

void TuiRenderer::draw_help_overlay(Buffer& buf, Rect area) const {
    if (area.width < 8 || area.height < 4) return;
    const std::string body = help_text_full();
    std::vector<std::string> source;
    for (std::string_view l : split_lines_view(body)) {
        source.emplace_back(l);
    }
    const Rect r = centered_overlay_rect(area, source);
    buf.clear_rect(r);
    buf.render_box(r, Line::styled(" Keys ", Style{}.with_fg(Color::light_blue())),
                   Style{}.with_fg(Color::light_blue()));
    const Rect inner = r.inner(1, 1);
    buf.clear_rect(inner);
    std::vector<Line> lines;
    const std::size_t room = inner.height;
    for (std::size_t i = 0; i < source.size() && lines.size() < room; ++i) {
        if (i + 1 == room && source.size() > room) {
            lines.push_back(Line::styled(std::string(theme::ELLIPSIS) + " see /help for the full table", Style{}));
            break;
        }
        lines.push_back(Line::styled(fit_plain_width(source[i], inner.width), Style{}));
    }
    buf.render_wrapped_lines(inner, lines, 0);
    // Bottom border hint " Esc close "
    if (r.width > 14) {
        const std::string hint = " Esc close ";
        buf.set_string(static_cast<std::uint16_t>(r.x + 1), static_cast<std::uint16_t>(r.bottom() - 1),
                       hint, Style{}.with_fg(Color::dark_gray()));
    }
}

void TuiRenderer::draw_confirm_overlay(Buffer& buf, Rect area) const {
    if (area.width < 8 || area.height < 4) return;
    const std::string body = confirm_action_.has_value()
        ? confirm_text_for(*confirm_action_,
                           confirm_target_key_.has_value()
                               ? std::optional<std::string_view>(*confirm_target_key_)
                               : std::nullopt,
                           pending_confirm_command_.has_value()
                               ? std::optional<std::string_view>(*pending_confirm_command_)
                               : std::nullopt)
        : armed_confirm_text();
    std::vector<std::string> source;
    for (std::string_view l : split_lines_view(body)) {
        source.emplace_back(l);
    }
    const Rect r = centered_overlay_rect(area, source);
    buf.clear_rect(r);
    buf.render_box(r, Line::styled(" Confirm ", Style{}.with_fg(Color::yellow())),
                   Style{}.with_fg(Color::yellow()));
    const Rect inner = r.inner(1, 1);
    buf.clear_rect(inner);
    std::vector<Line> lines;
    for (std::size_t i = 0; i < source.size() && i < inner.height; ++i) {
        lines.push_back(Line::styled(fit_plain_width(source[i], inner.width), Style{}));
    }
    buf.render_wrapped_lines(inner, lines, 0);
    if (r.width > 14) {
        const std::string hint = " Esc close ";
        buf.set_string(static_cast<std::uint16_t>(r.x + 1), static_cast<std::uint16_t>(r.bottom() - 1),
                       hint, Style{}.with_fg(Color::dark_gray()));
    }
}

// ── Input polling and terminal event handling ───────────────────────────────

std::optional<std::string> TuiRenderer::poll_input() {
    if (backend_) {
        while (auto ev = backend_->poll_event(std::chrono::milliseconds(0))) {
            if (auto sub = handle_terminal_event(*ev); sub.has_value()) {
                pending_submissions_.push_back(std::move(*sub));
            }
        }
    }
    if (dirty_) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_render_at_ >= std::chrono::milliseconds(25)) {
            flush();
        }
    } else if (is_animating()) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_render_at_ >= std::chrono::milliseconds(125)) {
            flush();
        }
    }
    if (!pending_submissions_.empty()) {
        std::string out = std::move(pending_submissions_.front());
        pending_submissions_.erase(pending_submissions_.begin());
        return out;
    }
    return std::nullopt;
}

std::optional<std::string> TuiRenderer::read_input() {
    // Commit any streaming buffers into transcript before awaiting next input.
    {
        if (!text_util::trim(steer_sentence_buffer_).empty()) {
            const std::string s = std::string(text_util::trim(steer_sentence_buffer_));
            steer_sentence_buffer_.clear();
            const std::string prefix = "Marmennill: ";
            if (!messages_.empty() && messages_.back().starts_with(prefix)) messages_.back().append(s);
            else messages_.push_back(prefix + s);
        }
        std::string acc;
        const std::string_view t = text_util::trim(current_thought_);
        if (!t.empty()) {
            acc.append("<think>\n").append(t).append("\n</think>\n");
            current_thought_.clear();
        }
        if (!current_content_.empty()) {
            acc.append(current_content_);
            current_content_.clear();
        }
        if (!text_util::trim(acc).empty()) {
            messages_.push_back(std::move(acc));
        }
    }
    status_line_ = "Ready";
    force_flush();

    while (true) {
        if (input_state_.aborted) {
            return std::nullopt;
        }
        if (!pending_submissions_.empty()) {
            std::string out = std::move(pending_submissions_.front());
            pending_submissions_.erase(pending_submissions_.begin());
            return out;
        }
        if (backend_) {
            const auto ev = backend_->poll_event(std::chrono::milliseconds(30));
            if (ev.has_value()) {
                if (auto sub = handle_terminal_event(*ev); sub.has_value()) {
                    dirty_ = false;
                    force_flush();
                    return sub;
                }
                if (input_state_.aborted) {
                    return std::nullopt;
                }
                dirty_ = false;
                force_flush();
            } else {
                if (dirty_ && std::chrono::steady_clock::now() - last_render_at_ >= std::chrono::milliseconds(25)) {
                    flush();
                } else if (is_animating() && std::chrono::steady_clock::now() - last_render_at_ >= std::chrono::milliseconds(125)) {
                    flush();
                }
            }
        } else {
            break;
        }
    }
    return std::nullopt;
}

std::optional<std::string> TuiRenderer::handle_terminal_event(const TerminalEvent& ev) {
    switch (ev.kind) {
        case TerminalEventKind::Key:
            return handle_key(ev.key);
        case TerminalEventKind::Paste: {
            if (ev.paste_text.empty()) return std::nullopt;
            std::string norm;
            norm.reserve(ev.paste_text.size());
            for (std::size_t i = 0; i < ev.paste_text.size(); ++i) {
                if (ev.paste_text[i] == '\r') {
                    norm.push_back('\n');
                    if (i + 1 < ev.paste_text.size() && ev.paste_text[i + 1] == '\n') ++i;
                } else {
                    norm.push_back(ev.paste_text[i]);
                }
            }
            if (!norm.empty() && norm.back() == '\n') norm.pop_back();
            if (norm.empty()) return std::nullopt;
            if (is_abort_armed()) {
                status_line_ = "Abort cancelled.";
                abort_armed_at_.reset();
                if (confirm_action_ == ConfirmAction::Abort) {
                    confirm_action_.reset();
                    if (overlay_ == OverlayState::Confirm) close_overlay();
                }
            }
            const std::string before = composer_.text();
            composer_.insert_str(norm);
            if (history_index_.has_value() && composer_.text() != before) history_index_.reset();
            dirty_ = true;
            return std::nullopt;
        }
        case TerminalEventKind::Resize:
            if (ev.cols > 0 && ev.rows > 0 && backend_) {
                // Clamp current scroll offsets
                chat_scroll_ = std::min(chat_scroll_, last_chat_max_scroll_);
                plan_scroll_ = std::min(plan_scroll_, last_plan_max_scroll_);
                subagent_scroll_ = std::min(subagent_scroll_, last_subagent_max_scroll_);
            }
            dirty_ = true;
            return std::nullopt;
    }
    return std::nullopt;
}

std::optional<std::string> TuiRenderer::handle_key(const KeyEvent& key) {
    const bool ctrl = key.has_ctrl();
    const bool alt = key.has_alt();
    const bool shift = key.has_shift();

    // Expire abort window if needed.
    if (abort_armed_at_.has_value() && !is_abort_armed()) {
        abort_armed_at_.reset();
        if (confirm_action_.has_value() && *confirm_action_ == ConfirmAction::Abort) {
            confirm_action_.reset();
            if (overlay_ == OverlayState::Confirm) close_overlay();
        }
    }

    // 1. Confirm overlay y/n (only when a ConfirmAction is held).
    if (!ctrl && !alt && overlay_ == OverlayState::Confirm && confirm_action_.has_value() &&
        key.kind == KeyCodeKind::Char) {
        const char32_t ch = static_cast<char32_t>(std::tolower(static_cast<unsigned char>(key.ch & 0x7F)));
        if (ch == 'y') {
            const ConfirmAction action = *confirm_action_;
            auto target_key = std::move(confirm_target_key_);
            auto pending_cmd = std::move(pending_confirm_command_);
            confirm_action_.reset();
            confirm_target_key_.reset();
            pending_confirm_command_.reset();
            abort_armed_at_.reset();
            close_overlay();
            dirty_ = true;
            switch (action) {
                case ConfirmAction::Abort:
                case ConfirmAction::Exit:
                    request_user_exit();
                    return std::nullopt;
                case ConfirmAction::CancelWorker: {
                    if (target_key.has_value() && !target_key->empty()) {
                        const bool cancelled = orchestrator::cancel_worker(*target_key);
                        if (cancelled) {
                            messages_.push_back("[CLI] Cancelled worker '" + *target_key + "'.");
                            status_line_ = "Cancelled worker '" + *target_key + "'.";
                        } else {
                            messages_.push_back("[CLI] No active worker matched '" + *target_key + "'.");
                            status_line_ = "No active worker matched '" + *target_key + "'.";
                        }
                    }
                    return std::nullopt;
                }
                case ConfirmAction::CancelAll: {
                    orchestrator::cancel_all_active_workers();
                    messages_.push_back("[CLI] Cancelled all active workers.");
                    status_line_ = "Cancelled all active workers.";
                    return std::nullopt;
                }
                case ConfirmAction::Reset: {
                    const std::string cmd = pending_cmd.value_or("/reset");
                    messages_.push_back("User: " + cmd);
                    // Reset renderer-local plan & message state and forward exact command to session loop.
                    plan_content_ = "No active execution plan.";
                    active_plan_task_.reset();
                    had_active_plan_ = false;
                    messages_.clear();
                    steer_traces_.clear();
                    steer_sentence_buffer_.clear();
                    current_thought_.clear();
                    current_content_.clear();
                    return cmd;
                }
            }
        }
        if (ch == 'n') {
            confirm_action_.reset();
            confirm_target_key_.reset();
            pending_confirm_command_.reset();
            abort_armed_at_.reset();
            close_overlay();
            status_line_ = "Action cancelled.";
            dirty_ = true;
            return std::nullopt;
        }
    }

    // 2. Global view keys.
    if (key.kind == KeyCodeKind::F) {
        disarm_abort_if_armed();
        switch (key.f_num) {
            case 1: open_help(); return std::nullopt;
            case 2: {
                ViewMode next = ViewMode::Transcript;
                if (view_mode_ == ViewMode::Split) next = ViewMode::Transcript;
                else if (view_mode_ == ViewMode::Transcript) next = ViewMode::Plan;
                else if (view_mode_ == ViewMode::Plan) next = ViewMode::Workers;
                else next = ViewMode::Split;
                set_view_mode(next);
                return std::nullopt;
            }
            case 3: set_view_mode(ViewMode::Transcript); return std::nullopt;
            case 4: set_view_mode(ViewMode::Plan); return std::nullopt;
            case 5: set_view_mode(ViewMode::Workers); return std::nullopt;
            default: break;
        }
    }

    if (key.kind == KeyCodeKind::Esc) {
        if (is_abort_armed()) {
            abort_armed_at_.reset();
            confirm_action_.reset();
            request_user_exit();
            return std::nullopt;
        }
        if (overlay_is_open(overlay_)) {
            close_overlay();
            return std::nullopt;
        }
        abort_armed_at_ = std::chrono::steady_clock::now();
        confirm_action_ = ConfirmAction::Abort;
        confirm_open_ = true;
        overlay_ = overlay_for_surface(confirm_open_, help_open_);
        status_line_ = "Abort armed. Press ESC again to abort.";
        dirty_ = true;
        return std::nullopt;
    }

    if (key.kind == KeyCodeKind::BackTab || (key.kind == KeyCodeKind::Tab && shift)) {
        disarm_abort_if_armed();
        cycle_focus_pane(false);
        return std::nullopt;
    }

    if (key.kind == KeyCodeKind::Tab) {
        disarm_abort_if_armed();
        // Ghost completion when draft is in slash-command mode.
        const std::string buf = composer_.text();
        if (const auto ctok = command_token(buf); ctok.has_value()) {
            if (const auto comp = suggest_command(buf); comp.has_value() && comp->size() > ctok->size()) {
                const std::string tail = comp->substr(ctok->size());
                const std::string before = composer_.text();
                // Replace first line token with completion + insert tail after token.
                auto& lines = composer_mut().lines();
                if (!lines.empty()) {
                    const std::string line0 = lines[0];
                    const std::string_view trimmed = text_util::trim_start(line0);
                    const std::size_t lead = line0.size() - trimmed.size();
                    const std::string rest(trimmed.substr(ctok->size()));
                    const std::string new_line = line0.substr(0, lead) + *comp + rest;
                    const std::size_t new_col = lead + comp->size();
                    composer_.set_text_and_cursor(new_line + (buf.size() > line0.size() ? buf.substr(line0.size()) : ""), new_col);
                }
                if (history_index_.has_value() && composer_.text() != before) history_index_.reset();
                dirty_ = true;
                return std::nullopt;
            }
        }
        cycle_focus_pane(true);
        return std::nullopt;
    }

    // 3. Ctrl chords.
    if (ctrl && !alt && key.kind == KeyCodeKind::Char) {
        const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(key.ch & 0x7F)));
        switch (c) {
            case 'c': {
                if (is_abort_armed()) {
                    abort_armed_at_.reset();
                    confirm_action_.reset();
                    request_user_exit();
                    return std::nullopt;
                }
                if (overlay_is_open(overlay_)) {
                    close_overlay();
                    return std::nullopt;
                }
                abort_armed_at_ = std::chrono::steady_clock::now();
                confirm_action_ = ConfirmAction::Abort;
                confirm_open_ = true;
                overlay_ = overlay_for_surface(confirm_open_, help_open_);
                status_line_ = "Abort armed. Press Ctrl+C again to abort.";
                dirty_ = true;
                return std::nullopt;
            }
            case 'd':
                disarm_abort_if_armed();
                show_confirm(ConfirmAction::Exit);
                status_line_ = "Confirm quit — y to quit, n or Esc to keep working.";
                return std::nullopt;
            case 'p': {
                disarm_abort_if_armed();
                const bool next_plan = !show_plan_panel_;
                set_view_mode(view_mode_for_panes(next_plan, show_subagent_panel_));
                return std::nullopt;
            }
            case 'a': {
                disarm_abort_if_armed();
                const bool next_workers = !show_subagent_panel_;
                set_view_mode(view_mode_for_panes(show_plan_panel_, next_workers));
                return std::nullopt;
            }
            case 't':
                disarm_abort_if_armed();
                show_thought_ = !show_thought_;
                dirty_ = true;
                return std::nullopt;
            case 'f':
                disarm_abort_if_armed();
                set_follow(!follow_);
                return std::nullopt;
            case 'x':
                disarm_abort_if_armed();
                if (focus_ == FocusPane::Workers && !subagents_.empty()) {
                    const std::size_t idx = std::min(selected_subagent_idx_, subagents_.size() - 1);
                    confirm_target_key_ = subagents_[idx].name;
                    show_confirm(ConfirmAction::CancelWorker);
                    status_line_ = "Confirm cancel of worker '" + subagents_[idx].name + "' — y to cancel it, n or Esc to keep running.";
                } else {
                    messages_.push_back("[CLI] Ctrl+X asks to cancel the selected roster row of the Workers pane — press Ctrl+A or F5 to focus it.");
                    status_line_ = "Ctrl+X asks to cancel the selected roster row of the Workers pane.";
                    dirty_ = true;
                }
                return std::nullopt;
            case 'z': {
                disarm_abort_if_armed();
                const std::string before = composer_.text();
                composer_.undo();
                if (history_index_.has_value() && composer_.text() != before) history_index_.reset();
                dirty_ = true;
                return std::nullopt;
            }
            case 'y': {
                disarm_abort_if_armed();
                if (key.ch == 'y' || key.ch == 'Y') {
                    const std::string before = composer_.text();
                    composer_.redo();
                    if (history_index_.has_value() && composer_.text() != before) history_index_.reset();
                    dirty_ = true;
                    return std::nullopt;
                }
                break;
            }
            case 'j':
                disarm_abort_if_armed();
                composer_.insert_newline();
                dirty_ = true;
                return std::nullopt;
            default:
                return std::nullopt;
        }
    }

    // 4. Enter / newline.
    if (key.kind == KeyCodeKind::Enter) {
        if (ctrl || alt || shift) {
            composer_.insert_newline();
            dirty_ = true;
            return std::nullopt;
        }
        return submit_composer();
    }
    if (key.kind == KeyCodeKind::Char && key.ch == '\n') {
        composer_.insert_newline();
        dirty_ = true;
        return std::nullopt;
    }

    // 5. Navigation keys.
    if (key.kind == KeyCodeKind::Up || key.kind == KeyCodeKind::Down) {
        const bool up = (key.kind == KeyCodeKind::Up);
        if (ctrl) {
            // History walk
            if (up) {
                if (!history_.empty()) {
                    std::optional<std::size_t> step;
                    if (!history_index_.has_value()) {
                        input_draft_ = composer_.text();
                        step = history_.size() - 1;
                    } else if (*history_index_ > 0) {
                        step = *history_index_ - 1;
                    }
                    if (step.has_value()) {
                        history_index_ = step;
                        composer_.set_text(history_[*step]);
                        dirty_ = true;
                    }
                }
            } else if (history_index_.has_value()) {
                if (*history_index_ + 1 < history_.size()) {
                    history_index_ = *history_index_ + 1;
                    composer_.set_text(history_[*history_index_]);
                } else {
                    history_index_.reset();
                    composer_.set_text(input_draft_);
                }
                dirty_ = true;
            }
            return std::nullopt;
        }
        if (focus_pane_composer_has_focus(focus_)) {
            const auto [row, col] = composer_.cursor_row_col();
            const std::size_t last = composer_.lines().size() - 1;
            if ((up && row > 0) || (!up && row < last)) {
                if (up) composer_.move_up(); else composer_.move_down();
                dirty_ = true;
                return std::nullopt;
            }
            // Scroll transcript when caret is at edge.
            if (up) {
                const std::uint16_t target = chat_scroll_ > 0 ? static_cast<std::uint16_t>(chat_scroll_ - 1) : 0;
                if (target != chat_scroll_) {
                    chat_scroll_ = target;
                    if (follow_) set_follow(false);
                    unread_since_unfollow_ = std::max<std::size_t>(unread_since_unfollow_, last_chat_max_scroll_ > chat_scroll_ ? last_chat_max_scroll_ - chat_scroll_ : 1);
                    dirty_ = true;
                }
            } else {
                const std::uint16_t target = static_cast<std::uint16_t>(
                    std::min<std::size_t>(static_cast<std::size_t>(chat_scroll_) + 1, last_chat_max_scroll_));
                if (target != chat_scroll_ || (follow_ && target == last_chat_max_scroll_ && !follow_)) {
                    chat_scroll_ = target;
                    if (target >= last_chat_max_scroll_ && last_chat_max_scroll_ > 0) set_follow(true);
                    dirty_ = true;
                }
            }
            return std::nullopt;
        }
        if (focus_ == FocusPane::Transcript) {
            if (up) {
                if (chat_scroll_ > 0) {
                    chat_scroll_ = static_cast<std::uint16_t>(chat_scroll_ - 1);
                    set_follow(false);
                    dirty_ = true;
                }
            } else {
                const std::uint16_t target = static_cast<std::uint16_t>(
                    std::min<std::size_t>(static_cast<std::size_t>(chat_scroll_) + 1, last_chat_max_scroll_));
                if (target != chat_scroll_) {
                    chat_scroll_ = target;
                    if (target >= last_chat_max_scroll_ && last_chat_max_scroll_ > 0) set_follow(true);
                    dirty_ = true;
                }
            }
        } else if (focus_ == FocusPane::Plan) {
            if (up) {
                if (plan_scroll_ > 0) {
                    plan_scroll_ = static_cast<std::uint16_t>(plan_scroll_ - 1);
                    plan_auto_scroll_ = false;
                    dirty_ = true;
                } else if (plan_auto_scroll_ && last_plan_max_scroll_ > 0) {
                    plan_auto_scroll_ = false;
                    dirty_ = true;
                }
            } else {
                const std::uint16_t target = static_cast<std::uint16_t>(
                    std::min<std::size_t>(static_cast<std::size_t>(plan_scroll_) + 1, last_plan_max_scroll_));
                if (target != plan_scroll_) {
                    plan_scroll_ = target;
                    plan_auto_scroll_ = false;
                    dirty_ = true;
                }
            }
        } else if (focus_ == FocusPane::Workers) {
            // Shift+Up/Down scrolls roster; plain Up/Down scrolls detail.
            const std::size_t sel = subagents_.empty() ? 0 : std::min(selected_subagent_idx_, subagents_.size() - 1);
            std::size_t lower = 0, upper = 0;
            roster_window_lower_upper(subagents_.size(), sel, 4, lower, upper);
            const std::size_t cur = std::clamp<std::size_t>(subagent_list_scroll_, lower, upper);
            const std::size_t target = up
                ? (cur > lower ? cur - 1 : lower)
                : std::min(upper, cur + 1);
            if (target != cur) {
                subagent_list_scroll_ = static_cast<std::uint16_t>(target);
                dirty_ = true;
            } else if (up) {
                if (subagent_scroll_ > 0) {
                    subagent_scroll_ = static_cast<std::uint16_t>(subagent_scroll_ - 1);
                    subagent_autoscroll_ = false;
                    dirty_ = true;
                }
            } else {
                const std::uint16_t target_d = static_cast<std::uint16_t>(
                    std::min<std::size_t>(static_cast<std::size_t>(subagent_scroll_) + 1, last_subagent_max_scroll_));
                if (target_d != subagent_scroll_) {
                    subagent_scroll_ = target_d;
                    if (target_d >= last_subagent_max_scroll_ && last_subagent_max_scroll_ > 0) subagent_autoscroll_ = true;
                    dirty_ = true;
                }
            }
        }
        return std::nullopt;
    }

    if (key.kind == KeyCodeKind::PageUp || key.kind == KeyCodeKind::PageDown) {
        if (focus_ == FocusPane::Input) {
            return std::nullopt;
        }
        const bool up = (key.kind == KeyCodeKind::PageUp);
        const std::uint16_t amt = 10;
        if (focus_ == FocusPane::Transcript) {
            if (up) {
                const std::uint16_t target = chat_scroll_ > amt ? static_cast<std::uint16_t>(chat_scroll_ - amt) : 0;
                if (target != chat_scroll_) {
                    chat_scroll_ = target;
                    if (focus_ == FocusPane::Transcript || last_chat_max_scroll_ > 0) set_follow(false);
                    if (!follow_) unread_since_unfollow_ = std::max<std::size_t>(unread_since_unfollow_, last_chat_max_scroll_ > chat_scroll_ ? last_chat_max_scroll_ - chat_scroll_ : 1);
                    dirty_ = true;
                }
            } else {
                const std::uint16_t target = static_cast<std::uint16_t>(
                    std::min<std::size_t>(static_cast<std::size_t>(chat_scroll_) + amt, last_chat_max_scroll_));
                if (target != chat_scroll_) {
                    chat_scroll_ = target;
                    if (target >= last_chat_max_scroll_ && last_chat_max_scroll_ > 0) set_follow(true);
                    dirty_ = true;
                }
            }
        } else if (focus_ == FocusPane::Plan) {
            if (up) {
                const std::uint16_t target = plan_scroll_ > amt ? static_cast<std::uint16_t>(plan_scroll_ - amt) : 0;
                if (target != plan_scroll_ || (plan_auto_scroll_ && last_plan_max_scroll_ > 0)) {
                    plan_scroll_ = target;
                    plan_auto_scroll_ = false;
                    dirty_ = true;
                }
            } else {
                const std::uint16_t target = static_cast<std::uint16_t>(
                    std::min<std::size_t>(static_cast<std::size_t>(plan_scroll_) + amt, last_plan_max_scroll_));
                if (target != plan_scroll_) {
                    plan_scroll_ = target;
                    plan_auto_scroll_ = false;
                    dirty_ = true;
                }
            }
        } else if (focus_ == FocusPane::Workers) {
            if (up) {
                const std::uint16_t target = subagent_scroll_ > amt ? static_cast<std::uint16_t>(subagent_scroll_ - amt) : 0;
                if (target != subagent_scroll_) {
                    subagent_scroll_ = target;
                    subagent_autoscroll_ = false;
                    dirty_ = true;
                }
            } else {
                const std::uint16_t target = static_cast<std::uint16_t>(
                    std::min<std::size_t>(static_cast<std::size_t>(subagent_scroll_) + amt, last_subagent_max_scroll_));
                if (target != subagent_scroll_) {
                    subagent_scroll_ = target;
                    if (target >= last_subagent_max_scroll_ && last_subagent_max_scroll_ > 0) subagent_autoscroll_ = true;
                    dirty_ = true;
                }
            }
        }
        return std::nullopt;
    }

    if (key.kind == KeyCodeKind::Left || key.kind == KeyCodeKind::Right) {
        const bool right = (key.kind == KeyCodeKind::Right);
        if (focus_ == FocusPane::Workers && !subagents_.empty()) {
            if (right && selected_subagent_idx_ + 1 < subagents_.size()) {
                ++selected_subagent_idx_;
                subagent_autoscroll_ = true;
                dirty_ = true;
                return std::nullopt;
            }
            if (!right && selected_subagent_idx_ > 0) {
                --selected_subagent_idx_;
                subagent_autoscroll_ = true;
                dirty_ = true;
                return std::nullopt;
            }
        }
        if (right) composer_.move_right(); else composer_.move_left();
        dirty_ = true;
        return std::nullopt;
    }

    if (key.kind == KeyCodeKind::Home || key.kind == KeyCodeKind::End) {
        const bool home = (key.kind == KeyCodeKind::Home);
        if (focus_pane_composer_has_focus(focus_)) {
            if (home) composer_.move_home(); else composer_.move_end();
            dirty_ = true;
            return std::nullopt;
        }
        if (focus_ == FocusPane::Transcript) {
            if (home) {
                if (chat_scroll_ != 0) {
                    chat_scroll_ = 0;
                    set_follow(false);
                    unread_since_unfollow_ = std::max<std::size_t>(unread_since_unfollow_, last_chat_max_scroll_);
                    dirty_ = true;
                }
            } else {
                if (chat_scroll_ != last_chat_max_scroll_) {
                    chat_scroll_ = last_chat_max_scroll_;
                    if (last_chat_max_scroll_ > 0) set_follow(true);
                    dirty_ = true;
                }
            }
        } else if (focus_ == FocusPane::Plan) {
            const std::uint16_t target = home ? 0 : last_plan_max_scroll_;
            if (target != plan_scroll_ || (plan_auto_scroll_ && last_plan_max_scroll_ > 0)) {
                plan_scroll_ = target;
                plan_auto_scroll_ = false;
                dirty_ = true;
            }
        } else if (focus_ == FocusPane::Workers) {
            if (home) {
                if (subagent_scroll_ != 0) {
                    subagent_scroll_ = 0;
                    subagent_autoscroll_ = false;
                    dirty_ = true;
                }
            } else {
                if (subagent_scroll_ != last_subagent_max_scroll_) {
                    subagent_scroll_ = last_subagent_max_scroll_;
                    if (last_subagent_max_scroll_ > 0) subagent_autoscroll_ = true;
                    dirty_ = true;
                }
            }
        }
        return std::nullopt;
    }

    if (key.kind == KeyCodeKind::Backspace || key.kind == KeyCodeKind::Delete) {
        if (is_abort_armed()) {
            status_line_ = "Abort cancelled.";
            abort_armed_at_.reset();
            if (confirm_action_ == ConfirmAction::Abort) {
                confirm_action_.reset();
                if (overlay_ == OverlayState::Confirm) close_overlay();
            }
        }
        const std::string before = composer_.text();
        if (key.kind == KeyCodeKind::Backspace) composer_.backspace(); else composer_.del();
        if (history_index_.has_value() && composer_.text() != before) history_index_.reset();
        dirty_ = true;
        return std::nullopt;
    }

    // 6. Printable characters.
    if (key.kind == KeyCodeKind::Char) {
        if (!ctrl && !alt && key.ch == 0x08) {
            const std::string before = composer_.text();
            composer_.backspace();
            if (history_index_.has_value() && composer_.text() != before) history_index_.reset();
            dirty_ = true;
            return std::nullopt;
        }
        if (!ctrl && !alt && key.ch == 0x7F) {
            const std::string before = composer_.text();
            composer_.del();
            if (history_index_.has_value() && composer_.text() != before) history_index_.reset();
            dirty_ = true;
            return std::nullopt;
        }
        if (!ctrl && !alt && key.ch == '?' && composer_.is_empty()) {
            open_help();
            return std::nullopt;
        }
        // Printable during armed abort disarms and inserts.
        if (is_abort_armed()) {
            status_line_ = "Abort cancelled.";
            abort_armed_at_.reset();
            if (confirm_action_ == ConfirmAction::Abort) {
                confirm_action_.reset();
                if (overlay_ == OverlayState::Confirm) close_overlay();
            }
        }
        // Printable while Help overlay is open: dismiss help first? Only Esc/F1 closes; in Rust
        // overlay does not block textarea per §4.4 except modal surface. Wait: Help overlay is modal;
        // Esc closes it. But in Rust printable still reaches composer in every focus. If overlay is Confirm
        // without action (abort armed), printable disarms above and enters composer.
        const std::string before = composer_.text();
        composer_.insert_char(key.ch);
        if (history_index_.has_value() && composer_.text() != before) history_index_.reset();
        dirty_ = true;
        return std::nullopt;
    }

    return std::nullopt;
}

std::optional<std::string> TuiRenderer::submit_composer() {
    const std::string line = composer_.text();
    composer_.set_text("");
    history_index_.reset();

    if (text_util::trim(line).empty()) {
        return std::nullopt;
    }

    // 1. Destructive commands enter confirm overlay first.
    if (ui::submission_is_single_line(line)) {
        const std::string trimmed = std::string(text_util::trim(line));
        const std::string lower = text_util::to_ascii_lower(trimmed);
        if (ui::is_reset_command(lower) || lower == "/reset" || lower == "/clear") {
            pending_confirm_command_ = trimmed;
            show_confirm(ConfirmAction::Reset);
            status_line_ = "Confirm " + trimmed + " — y to run it, n or Esc to keep working.";
            dirty_ = true;
            return std::nullopt;
        }
        if (lower == "/cancel-all") {
            show_confirm(ConfirmAction::CancelAll);
            status_line_ = "Confirm /cancel-all — y to cancel all active workers, n or Esc to keep working.";
            dirty_ = true;
            return std::nullopt;
        }
        if (lower.rfind("/cancel ", 0) == 0) {
            const std::string target(text_util::trim(trimmed.substr(8)));
            if (!target.empty()) {
                confirm_target_key_ = target;
                show_confirm(ConfirmAction::CancelWorker);
                status_line_ = "Confirm /cancel " + target + " — y to cancel this worker, n or Esc to keep running.";
                dirty_ = true;
                return std::nullopt;
            }
        }
        if (ui::is_abort_command(lower) || lower == "/exit" || lower == "/quit" ||
            lower == "/abort" || lower == "/q" || lower == "/stop" || lower == ":q" || lower == ":q!") {
            confirm_action_ = ConfirmAction::Exit;
            confirm_open_ = true;
            overlay_ = overlay_for_surface(confirm_open_, help_open_);
            status_line_ = "Confirm " + trimmed + " — y to quit, n or Esc to keep working.";
            dirty_ = true;
            return std::nullopt;
        }
    }

    // 2. Slash commands answered by TUI itself.
    if (ui::submission_is_single_line(line)) {
        const std::string trimmed(text_util::trim(line));
        const auto tok_opt = command_token(trimmed);
        if (tok_opt.has_value()) {
            const std::string name = text_util::to_ascii_lower(*tok_opt);
            std::string arg = trimmed.size() > tok_opt->size()
                ? std::string(text_util::trim(trimmed.substr(tok_opt->size())))
                : std::string{};
            auto notice = [&](const std::string& text) {
                messages_.push_back("[CLI] " + text);
                status_line_ = first_line_of(text);
                dirty_ = true;
            };
            auto parse_on_off = [&](std::optional<bool>& out) -> bool {
                if (arg.empty()) { out = std::nullopt; return true; }
                if (arg == "on") { out = true; return true; }
                if (arg == "off") { out = false; return true; }
                return false;
            };

            if (name == "/help" && arg.empty()) {
                messages_.push_back("[CLI] " + help_text_full());
                dirty_ = true;
                return std::nullopt;
            }
            if (name == "/thought" && arg.empty()) {
                show_thought_ = !show_thought_;
                messages_.push_back(std::string("[CLI] Thinking display: ") + (show_thought_ ? "ON" : "OFF"));
                status_line_ = show_thought_ ? "Thinking display: ON" : "Thinking display: OFF";
                dirty_ = true;
                return std::nullopt;
            }
            if (name == "/error" && arg.empty()) {
                if (sticky_error_.has_value()) {
                    messages_.push_back("✗ " + sticky_error_->category + "\n" + sticky_error_->detail + "\nsee .marmel/marmel.log");
                } else {
                    messages_.push_back("[CLI] No error recorded to recall: the sticky last-error buffer is empty.");
                }
                dirty_ = true;
                return std::nullopt;
            }
            if (name == "/split" && arg.empty()) {
                set_view_mode(ViewMode::Split);
                notice("View mode M4 Split (split)");
                return std::nullopt;
            }
            if (name == "/transcript" && arg.empty()) {
                set_view_mode(ViewMode::Transcript);
                notice("View mode M1 Transcript (transcript)");
                return std::nullopt;
            }
            if (name == "/plan") {
                std::optional<bool> on;
                if (parse_on_off(on)) {
                    const bool next = on.value_or(!show_plan_panel_);
                    set_view_mode(view_mode_for_panes(next, show_subagent_panel_));
                    notice(std::string("Plan pane ") + (show_plan_panel_ ? "on" : "off") + " (Ctrl+P does the same)");
                    return std::nullopt;
                }
                notice("/plan takes on|off — \"/plan " + arg + "\" was not run.");
                return std::nullopt;
            }
            if (name == "/workers") {
                std::optional<bool> on;
                if (parse_on_off(on)) {
                    const bool next = on.value_or(!show_subagent_panel_);
                    set_view_mode(view_mode_for_panes(show_plan_panel_, next));
                    notice(std::string("Workers pane ") + (show_subagent_panel_ ? "on" : "off") + " (Ctrl+A does the same)");
                    return std::nullopt;
                }
                notice("/workers takes on|off — \"/workers " + arg + "\" was not run.");
                return std::nullopt;
            }
            if (name == "/follow") {
                std::optional<bool> on;
                if (parse_on_off(on)) {
                    const bool next = on.value_or(!follow_);
                    set_follow(next);
                    notice(std::string("Transcript follow ") + (follow_ ? "on" : "off") + " (Ctrl+F does the same)");
                    return std::nullopt;
                }
                notice("/follow takes on|off — \"/follow " + arg + "\" was not run.");
                return std::nullopt;
            }
            if (name == "/mode") {
                if (arg.empty()) {
                    notice("View mode " + std::string(view_mode_label(view_mode_)) +
                           " — /mode transcript|plan|workers|split");
                    return std::nullopt;
                }
                const auto m = view_mode_from_tag(text_util::to_ascii_lower(arg));
                if (m.has_value()) {
                    set_view_mode(*m);
                    notice("View mode " + std::string(view_mode_label(*m)) + " (" + std::string(view_mode_tag(*m)) + ")");
                    return std::nullopt;
                }
                notice("/mode takes transcript|plan|workers|split — \"/mode " + arg + "\" was not run.");
                return std::nullopt;
            }
            // Unknown slash command (not in table and not destructive) -> notice, never sent to model.
            bool known_cmd = false;
            for (const auto& c : slash_commands()) {
                if (text_util::eq_ignore_ascii_case(c.name, *tok_opt)) {
                    known_cmd = true;
                    break;
                }
            }
            if (known_cmd && !arg.empty() && name != "/cancel") {
                notice(name + " takes no argument — \"" + name + " " + arg + "\" was not run.");
                return std::nullopt;
            }
            if (!known_cmd) {
                notice(*tok_opt + " is not a command — /help prints the command table, F1 the key legend.");
                return std::nullopt;
            }
        }
    }

    // 3. Normal user submission.
    const std::string trimmed(text_util::trim(line));
    if (history_.empty() || history_.back() != trimmed) {
        history_.push_back(trimmed);
    }
    input_draft_.clear();
    const std::size_t user_tokens = manager::count_text_tokens(line);
    tokens_in_ += user_tokens;
    messages_.push_back("User: " + trimmed);

    if (ui::is_bare_abort_word(line)) {
        messages_.push_back(
            "[CLI] That is steering text, not a command: a bare stop / cancel / exit / quit / q / abort "
            "never ends the session. Use /exit (or Ctrl+D) for a confirmed quit, or Esc twice to arm abort.");
        status_line_ = "Steering text: " + trimmed + " — use /exit for a confirmed quit";
    }
    dirty_ = true;
    return line;
}

// ── Session capture / restore ───────────────────────────────────────────────

session::UiSection TuiRenderer::capture_ui() const {
    session::UiSection sec;
    sec.chat_messages = messages_;
    sec.status_line = status_line_;
    for (const auto& d : subagents_) {
        session::SubagentPanel pan;
        pan.name = d.name;
        pan.task_id = d.task_id;
        pan.prompt = d.prompt;
        pan.logs = d.logs;
        pan.thinking = d.thinking;
        pan.content = d.content;
        pan.is_active = d.is_active;
        pan.context_tokens = d.context_tokens;
        pan.worked_duration_secs = static_cast<double>(d.worked_duration.count()) / 1000.0;
        if (d.started_at.has_value()) {
            pan.started_at = session::TimePoint::from_instant(*d.started_at);
        }
        if (d.last_activity_at.has_value()) {
            pan.last_activity_at = session::TimePoint::from_instant(*d.last_activity_at);
        }
        if (auto it = subagent_turn_thinking_.find(d.name); it != subagent_turn_thinking_.end()) {
            pan.turn_thinking = it->second;
        }
        if (auto it = subagent_is_thinking_.find(d.name); it != subagent_is_thinking_.end()) {
            pan.is_thinking = it->second;
        }
        if (d.queue.has_value()) {
            pan.queue = session::QueuePanel{d.queue->position, d.queue->of};
        }
        pan.paused = d.paused;
        sec.subagent_panels.push_back(std::move(pan));
    }
    sec.composer.input_text = composer_.text();
    sec.composer.cursor = composer_.cursor_byte_offset();
    sec.composer.input_draft = input_draft_;
    sec.composer.history = history_;
    sec.composer.history_index = history_index_;

    sec.view.chat_scroll = chat_scroll_;
    sec.view.plan_scroll = plan_scroll_;
    sec.view.subagent_scroll = subagent_scroll_;
    sec.view.subagent_list_scroll = subagent_list_scroll_;
    sec.view.selected_subagent_idx = selected_subagent_idx_;
    sec.view.focused_panel = std::string(focus_pane_tag(focus_));
    sec.view.show_thought = show_thought_;
    sec.view.show_subagent_panel = show_subagent_panel_;
    sec.view.show_plan_panel = show_plan_panel_;
    sec.view.chat_auto_scroll = follow_;
    sec.view.subagent_autoscroll = subagent_autoscroll_;
    sec.view.plan_auto_scroll = plan_auto_scroll_;
    sec.view.view_mode = std::string(view_mode_tag(view_mode_));
    sec.view.follow = follow_;

    sec.budgets.thinking_budgets = thinking_budgets_;
    sec.budgets.default_thinking_budget = default_thinking_budget_;

    sec.plan_content = plan_content_;
    sec.had_active_plan = had_active_plan_;
    sec.active_plan_task = active_plan_task_;
    if (plan_start_time_.has_value()) {
        sec.plan_start = session::TimePoint::from_instant(*plan_start_time_);
    }
    if (plan_completed_time_.has_value()) {
        sec.plan_completed = session::TimePoint::from_instant(*plan_completed_time_);
    }
    sec.current_thought = current_thought_;
    sec.current_content = current_content_;
    sec.active_agent = active_agent_;
    sec.steer_sentence_buffer = steer_sentence_buffer_;
    sec.tokens_in = tokens_in_;
    sec.tokens_out = tokens_out_;
    sec.orchestrator_context_tokens = orchestrator_context_tokens_;
    sec.abort_armed = is_abort_armed();
    if (abort_armed_at_.has_value()) {
        sec.abort_armed_at = session::TimePoint::from_instant(*abort_armed_at_);
    }
    return sec;
}

void TuiRenderer::restore_panes(const session::UiSection& section) {
    messages_ = section.chat_messages;
    status_line_ = section.status_line;

    subagents_.clear();
    subagent_turn_thinking_.clear();
    subagent_is_thinking_.clear();
    for (const auto& pan : section.subagent_panels) {
        SubagentDetail d;
        d.name = pan.name;
        d.task_id = pan.task_id;
        d.prompt = pan.prompt;
        if (pan.started_at.has_value()) d.started_at = pan.started_at->to_instant();
        d.worked_duration = std::chrono::milliseconds(
            static_cast<long long>(std::max(0.0, pan.worked_duration_secs) * 1000.0));
        if (pan.last_activity_at.has_value()) d.last_activity_at = pan.last_activity_at->to_instant();
        d.logs = pan.logs;
        d.thinking = pan.thinking;
        d.content = pan.content;
        d.is_active = pan.is_active;
        d.context_tokens = pan.context_tokens;
        if (pan.queue.has_value()) d.queue = QueueState{pan.queue->position, pan.queue->of};
        d.paused = pan.paused;
        subagents_.push_back(std::move(d));
        if (pan.turn_thinking.has_value()) subagent_turn_thinking_[pan.name] = *pan.turn_thinking;
        if (pan.is_thinking.has_value()) subagent_is_thinking_[pan.name] = *pan.is_thinking;
    }

    const bool stores_plan_pane = !section.plan_content.empty();
    if (stores_plan_pane) {
        plan_content_ = section.plan_content;
        show_plan_panel_ = section.view.show_plan_panel;
        had_active_plan_ = section.had_active_plan;
        active_plan_task_ = section.active_plan_task;
    }
    current_thought_ = section.current_thought;
    current_content_ = section.current_content;
    if (section.active_agent.has_value() && !section.active_agent->empty()) {
        active_agent_ = *section.active_agent;
    }
    if (section.steer_sentence_buffer.has_value()) {
        steer_sentence_buffer_ = *section.steer_sentence_buffer;
    }

    // Composer
    composer_.set_text_and_cursor(section.composer.input_text, section.composer.cursor);
    input_draft_ = section.composer.input_draft;
    history_ = section.composer.history;
    history_index_ = section.composer.history_index;

    // Toggles & view state
    show_thought_ = section.view.show_thought;
    show_subagent_panel_ = section.view.show_subagent_panel;
    subagent_autoscroll_ = section.view.subagent_autoscroll;
    plan_auto_scroll_ = section.view.plan_auto_scroll;
    follow_ = section.view.follow.value_or(section.view.chat_auto_scroll);

    ViewMode restored_mode = view_mode_for_panes(show_plan_panel_, show_subagent_panel_);
    if (section.view.view_mode.has_value()) {
        if (const auto parsed = view_mode_from_tag(*section.view.view_mode); parsed.has_value()) {
            restored_mode = *parsed;
        }
    }
    set_view_mode(restored_mode);
    if (const auto fp = focus_pane_from_tag(section.view.focused_panel); fp.has_value()) {
        set_focus(*fp);
    }
    set_follow(section.view.follow.value_or(section.view.chat_auto_scroll));
    if (overlay_ == OverlayState::Confirm) {
        close_overlay();
    }

    // Scroll & selection
    chat_scroll_ = section.view.chat_scroll;
    plan_scroll_ = section.view.plan_scroll;
    subagent_scroll_ = section.view.subagent_scroll;
    subagent_list_scroll_ = section.view.subagent_list_scroll;
    selected_subagent_idx_ = section.view.selected_subagent_idx;

    if (section.plan_start.has_value()) plan_start_time_ = section.plan_start->to_instant();
    else plan_start_time_.reset();
    if (section.plan_completed.has_value()) plan_completed_time_ = section.plan_completed->to_instant();
    else plan_completed_time_.reset();

    // Witness warnings
    if (section.tokens_in != tokens_in_) {
        messages_.push_back("[CLI] Restore warning: tokens_in witness " + std::to_string(section.tokens_in) +
                            " != this process's live " + std::to_string(tokens_in_));
    }
    if (section.tokens_out != tokens_out_) {
        messages_.push_back("[CLI] Restore warning: tokens_out witness " + std::to_string(section.tokens_out) +
                            " != this process's live " + std::to_string(tokens_out_));
    }
    if (section.orchestrator_context_tokens != orchestrator_context_tokens_) {
        messages_.push_back("[CLI] Restore warning: orchestrator_context_tokens witness " +
                            std::to_string(section.orchestrator_context_tokens) +
                            " != this process's live " + std::to_string(orchestrator_context_tokens_));
    }
    abort_armed_at_.reset();
    if (section.abort_armed) {
        messages_.push_back(
            "[CLI] Not restorable after restart [Other] session: confirm-abort was armed when the session was captured; "
            "the armed window is not re-armed after a restart, so it was dropped.");
    }

    // Clamp scrolls to restored content.
    const std::size_t w = chat_scroll_ > 0 ? 80 : 0;
    (void)w;
    if (selected_subagent_idx_ >= subagents_.size()) {
        selected_subagent_idx_ = subagents_.empty() ? 0 : subagents_.size() - 1;
    }
    dirty_ = true;
}

void TuiRenderer::announce_restore(const session::RepairReport& report) {
    auto kind_label = [](session::NonRestorableKind k) -> std::string_view {
        switch (k) {
            case session::NonRestorableKind::CancellationToken: return "CancellationToken";
            case session::NonRestorableKind::JoinHandle: return "JoinHandle";
            case session::NonRestorableKind::PtyProcess: return "PtyProcess";
            case session::NonRestorableKind::DropGuard: return "DropGuard";
            case session::NonRestorableKind::PendingNotice: return "PendingNotice";
            case session::NonRestorableKind::HarnessStats: return "HarnessStats";
            case session::NonRestorableKind::ToolSchemaCharge: return "ToolSchemaCharge";
            case session::NonRestorableKind::WorkerHistory: return "WorkerHistory";
            case session::NonRestorableKind::Other: return "Other";
        }
        return "Other";
    };
    for (const auto& notice : report.notices) {
        if (!session::is_actionable_restore_notice(notice)) continue;
        messages_.push_back("[CLI] Not restorable after restart [" +
                            std::string(kind_label(notice.kind)) + "] " + notice.subject + ": " +
                            notice.detail);
    }
    for (const auto& warning : report.warnings) {
        if (!session::is_actionable_restore_warning(warning)) continue;
        messages_.push_back("[CLI] Restore warning: " + warning);
    }
    for (const auto& wc : report.worker_counts) {
        std::string rules = "no rule applied";
        if (!wc.applied_rules.empty()) {
            rules.clear();
            for (std::size_t i = 0; i < wc.applied_rules.size(); ++i) {
                if (i > 0) rules.append(", ");
                rules.append(wc.applied_rules[i]);
            }
        }
        messages_.push_back("[CLI] Worker " + wc.key + " history normalized: " +
                            std::to_string(wc.before) + " -> " + std::to_string(wc.after) +
                            " message(s) (" + rules + ")");
    }
    std::string status = "Session restored: " + std::to_string(report.ui_lines_restored) +
                         " pane line(s), " + std::to_string(report.workers_restored) + " worker(s)";
    if (!report.notices.empty()) {
        status.append(" — " + std::to_string(report.notices.size()) + " capability(s) lost");
    }
    status_line_ = std::move(status);
    dirty_ = true;
}

// ── Free functions ──────────────────────────────────────────────────────────

void leave_alt_screen() {
    AnsiTerminal::emergency_leave_alt_screen();
}

bool run(const config::Config& cfg,
         std::optional<std::string> initial,
         std::shared_ptr<orchestrator::OrchestratorManager> manager,
         std::string* err_out,
         bool* restore_refused_out) {
    TuiRenderer renderer;
    const auto res = session_runner::run_session(cfg, renderer, std::move(initial), std::move(manager));
    renderer.shutdown();
    if (restore_refused_out) *restore_refused_out = res.restore_refused.has_value();
    if (!res.ok) {
        if (err_out) *err_out = res.error;
        return false;
    }
    return true;
}

} // namespace marmel::ui::tui

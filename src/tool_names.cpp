// SPDX-License-Identifier: AGPL-3.0-only
// Named constants for wire-visible tool names, canonical alias vocabulary,
// and derived built-in tool table.
// Rust origin: src/tool_names.rs.

#include "marmel/tool_names.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "marmel/text_util.hpp"

namespace marmel::tool_names {

static_assert(CANONICAL_TOOL_NAMES.size() == 29);
static_assert(TOOL_ALIAS_TABLE.size() == 41);
static_assert(LEAVE_VERDICT_NAME_SUFFIXES.size() == 2);

std::string terminal_tool(std::string_view bare) {
    std::string out;
    out.reserve(TERMINAL_PREFIX.size() + bare.size());
    out.append(TERMINAL_PREFIX);
    out.append(bare);
    return out;
}

bool is_canonical_tool_name(std::string_view name) noexcept {
    return std::find(CANONICAL_TOOL_NAMES.begin(), CANONICAL_TOOL_NAMES.end(), name) !=
           CANONICAL_TOOL_NAMES.end();
}

std::optional<std::string_view> normalize_tool_alias(std::string_view name) noexcept {
    for (const auto& row : TOOL_ALIAS_TABLE) {
        if (row.first == name) {
            return row.second;
        }
    }
    for (std::string_view canonical : CANONICAL_TOOL_NAMES) {
        if (canonical == name) {
            return canonical;
        }
    }
    return std::nullopt;
}

std::string_view canonical_tool_spelling(std::string_view name) noexcept {
    const auto resolved = normalize_tool_alias(name);
    return resolved.has_value() ? *resolved : name;
}

std::vector<std::string_view> tool_spellings_for(std::string_view canonical) {
    const auto resolved = normalize_tool_alias(canonical);
    const std::string_view target = resolved.has_value() ? *resolved : canonical;
    std::vector<std::string_view> out;
    for (const auto& row : TOOL_ALIAS_TABLE) {
        if (row.second == target) {
            out.push_back(row.first);
        }
    }
    if (resolved.has_value() &&
        std::find(out.begin(), out.end(), *resolved) == out.end()) {
        out.push_back(*resolved);
    }
    return out;
}

bool is_sleep_tool_name(std::string_view name) noexcept {
    const auto resolved = normalize_tool_alias(name);
    return resolved.has_value() && *resolved == TERMINAL_SLEEP;
}

std::string fold_tool_spelling(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) {
        if (c == '_' || c == '-' || c == ' ' || c == '\t') {
            continue;
        }
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(c);
        }
    }
    return out;
}

bool is_sleep_tool_grammar_spelling(std::string_view name) {
    const std::string key = fold_tool_spelling(name);
    if (fold_tool_spelling(TERMINAL_SLEEP) == key) {
        return true;
    }
    for (const auto& row : TOOL_ALIAS_TABLE) {
        if (row.second == TERMINAL_SLEEP && fold_tool_spelling(row.first) == key) {
            return true;
        }
    }
    return false;
}

bool is_leave_verdict_tool_name(std::string_view name) {
    {
        const auto resolved = normalize_tool_alias(name);
        if (resolved.has_value() && *resolved == TERMINAL_LEAVE_VERDICT) {
            return true;
        }
    }
    const std::string lower = text_util::to_ascii_lower(name);
    {
        const auto resolved_lower = normalize_tool_alias(lower);
        if (resolved_lower.has_value() && *resolved_lower == TERMINAL_LEAVE_VERDICT) {
            return true;
        }
    }
    for (std::string_view suffix : LEAVE_VERDICT_NAME_SUFFIXES) {
        if (lower.size() >= suffix.size() &&
            std::string_view(lower).substr(lower.size() - suffix.size()) == suffix) {
            return true;
        }
    }
    return false;
}

const std::vector<std::string_view>& builtin_tool_name_table() {
    static const std::vector<std::string_view> table = [] {
        std::vector<std::string_view> out;
        out.reserve(CANONICAL_TOOL_NAMES.size() + TOOL_ALIAS_TABLE.size());
        for (std::string_view canonical : CANONICAL_TOOL_NAMES) {
            out.push_back(canonical);
        }
        for (const auto& row : TOOL_ALIAS_TABLE) {
            const std::string_view alias = row.first;
            if (!is_canonical_tool_name(alias)) {
                out.push_back(alias);
            }
        }
        return out;
    }();
    return table;
}

bool is_builtin_tool_name(std::string_view name) {
    const auto& table = builtin_tool_name_table();
    return std::find(table.begin(), table.end(), name) != table.end();
}

} // namespace marmel::tool_names

// SPDX-License-Identifier: AGPL-3.0-only
// Workspace search tools: gitignore-aware grep_search (PCRE2) and glob
// (brace expansion, deterministic depth-first sorted walk, 500 hard cap).
// Rust origin: src/harness/search.rs.
#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/harness/common.hpp"
#include "marmel/json.hpp"

namespace marmel::harness::search {

inline constexpr std::size_t GREP_HARD_CAP = 500;
inline constexpr std::size_t GLOB_HARD_CAP = 500;
inline constexpr std::string_view GREP_TRUNCATION_MARKER = "[grep_search truncated]";
inline constexpr std::string_view GLOB_TRUNCATION_MARKER = "[glob truncated]";
inline constexpr std::size_t MAX_GLOB_ALTERNATIVES = 64;
inline constexpr std::size_t MAX_GLOB_BRACE_DEPTH = 8;

/// Expand brace alternations `{a,b}` up to MAX_GLOB_BRACE_DEPTH and MAX_GLOB_ALTERNATIVES.
/// Returns nullopt and populates err_out on invalid/overflowing pattern.
std::optional<std::vector<std::string>> expand_braces(std::string_view pattern,
                                                      std::string* err_out = nullptr);

/// Match one segment-aware glob pattern (`*`, `**`, `?`, `\X`, literal `[...]`) against rel path.
bool glob_match(std::string_view pattern, std::string_view path);

DispatchOutcome grep_search(const Json& args);
DispatchOutcome glob(const Json& args);

} // namespace marmel::harness::search

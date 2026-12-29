// SPDX-License-Identifier: AGPL-3.0-only
// Workspace-confined filesystem tools: read_file (262144-byte cap + structured
// truncation report), write_file (atomic O_EXCL + rename), replace (exact +
// PCRE2 regex with expected_matches), path normalization & boundary checks.
// Rust origin: src/harness/fs.rs.
#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "marmel/harness/common.hpp"
#include "marmel/json.hpp"

namespace marmel::harness::fs {

inline constexpr std::string_view WORKSPACE_PREFIX = "/home/coder/workspace";
inline constexpr std::size_t READ_FILE_MAX_BYTES = 262144;
inline constexpr std::size_t READ_FILE_DEFAULT_LIMIT = 4000;
inline constexpr std::size_t READ_FILE_MIN_LIMIT = 2000;
inline constexpr std::size_t READ_FILE_MAX_LIMIT = 8000;
inline constexpr std::string_view READ_FILE_TRUNCATION_MARKER = "[read_file truncated]";

enum class PathFamily {
    Unix,
    Windows,
};

inline constexpr PathFamily current_path_family() noexcept {
#ifdef _WIN32
    return PathFamily::Windows;
#else
    return PathFamily::Unix;
#endif
}

std::string_view strip_windows_path_prefix(std::string_view raw) noexcept;
std::string normalize_for_compare_in_family(std::string_view raw, PathFamily family);
std::string normalize_for_compare(std::string_view raw);

/// Map `/home/coder/workspace/...` onto the active workspace root.
std::filesystem::path map_path(std::string_view path);

/// Validate and resolve `raw_path` strictly inside the active workspace root.
/// Blocks symlink escapes and `..` traversal.
std::optional<std::filesystem::path> resolve_safe_path(std::string_view raw_path,
                                                       std::string_view tool_name,
                                                       ToolError* err_out = nullptr);

/// Path containment check parameterized by PathFamily (for cross-platform unit tests).
bool path_within_in_family(std::string_view candidate,
                           std::string_view root,
                           PathFamily family);

/// Atomic file write (O_EXCL temp file in same dir + fsync + rename + cleanup on error).
bool write_file_atomic(const std::filesystem::path& target,
                       std::string_view content,
                       std::string* err_out = nullptr);

/// Argument extractors with legacy alias tolerance.
std::optional<std::string_view> str_arg(const Json& args,
                                        std::string_view key,
                                        std::string_view tool_name,
                                        ToolError* err_out = nullptr);
std::optional<std::size_t> usize_arg(const Json& args,
                                     std::string_view key,
                                     std::size_t default_val,
                                     std::string_view tool_name,
                                     ToolError* err_out = nullptr);

DispatchOutcome read_file(const Json& args);
DispatchOutcome write_file(const Json& args);
DispatchOutcome replace(const Json& args);

} // namespace marmel::harness::fs

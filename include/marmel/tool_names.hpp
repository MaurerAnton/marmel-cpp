// SPDX-License-Identifier: AGPL-3.0-only
// Named constants for wire-visible tool names, canonical alias vocabulary,
// and derived built-in tool table.
// Rust origin: src/tool_names.rs.
#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace marmel::tool_names {

inline constexpr std::string_view TOOL_DELEGATE_TASK = "delegate_task";
inline constexpr std::string_view TOOL_READ_FILE = "read_file";
inline constexpr std::string_view TOOL_WRITE_FILE = "write_file";
inline constexpr std::string_view TOOL_REPLACE = "replace";
inline constexpr std::string_view TOOL_RUN_COMMAND = "run_command";
inline constexpr std::string_view TOOL_GREP_SEARCH = "grep_search";
inline constexpr std::string_view TOOL_GLOB = "glob";
inline constexpr std::string_view TOOL_CREATE_PLAN = "create_plan";
inline constexpr std::string_view TOOL_ARCHIVE_PLAN = "archive_current_plan";
inline constexpr std::string_view TOOL_REBIRTH = "rebirth";
inline constexpr std::string_view TOOL_PTY_SPAWN = "pty_spawn";
inline constexpr std::string_view TOOL_PTY_WRITE = "pty_write";
inline constexpr std::string_view TOOL_PTY_READ = "pty_read";
inline constexpr std::string_view TOOL_PTY_CLOSE = "pty_close";
inline constexpr std::string_view TOOL_PTY_LIST = "pty_list";
inline constexpr std::string_view TOOL_LEAVE_VERDICT = "leave_verdict";
inline constexpr std::string_view TOOL_SLEEP = "sleep";
inline constexpr std::string_view TOOL_REPLY_TO_ARBITRATOR = "reply_to_arbitrator";
inline constexpr std::string_view TOOL_PAUSE_EXECUTION = "pause_execution";
inline constexpr std::string_view TOOL_PAUSE_SUBAGENT = "pause_subagent";
inline constexpr std::string_view TOOL_RESUME_SUBAGENT = "resume_subagent";

inline constexpr std::string_view TERMINAL_READ_FILE = "terminal__read_file";
inline constexpr std::string_view TERMINAL_WRITE_FILE = "terminal__write_file";
inline constexpr std::string_view TERMINAL_REPLACE = "terminal__replace";
inline constexpr std::string_view TERMINAL_RUN_COMMAND = "terminal__run_command";
inline constexpr std::string_view TERMINAL_GREP_SEARCH = "terminal__grep_search";
inline constexpr std::string_view TERMINAL_GLOB = "terminal__glob";
inline constexpr std::string_view TERMINAL_LIST_DIRECTORY = "terminal__list_directory";
inline constexpr std::string_view TOOL_LIST_DIRECTORY = "list_directory";
inline constexpr std::string_view TERMINAL_SLEEP = "terminal__sleep";
inline constexpr std::string_view TERMINAL_LEAVE_VERDICT = "terminal__leave_verdict";

inline constexpr std::string_view TERMINAL_PREFIX = "terminal__";

std::string terminal_tool(std::string_view bare);

inline constexpr std::array<std::string_view, 29> CANONICAL_TOOL_NAMES = {
    TOOL_DELEGATE_TASK,
    TOOL_CREATE_PLAN,
    TOOL_ARCHIVE_PLAN,
    TOOL_PAUSE_EXECUTION,
    TOOL_PAUSE_SUBAGENT,
    TOOL_RESUME_SUBAGENT,
    TOOL_READ_FILE,
    TERMINAL_READ_FILE,
    TOOL_WRITE_FILE,
    TERMINAL_WRITE_FILE,
    TOOL_REPLACE,
    TERMINAL_REPLACE,
    TOOL_RUN_COMMAND,
    TERMINAL_RUN_COMMAND,
    TOOL_GREP_SEARCH,
    TERMINAL_GREP_SEARCH,
    TOOL_GLOB,
    TERMINAL_GLOB,
    TOOL_SLEEP,
    TERMINAL_SLEEP,
    TOOL_REBIRTH,
    TOOL_LEAVE_VERDICT,
    TERMINAL_LEAVE_VERDICT,
    TOOL_REPLY_TO_ARBITRATOR,
    TOOL_PTY_SPAWN,
    TOOL_PTY_WRITE,
    TOOL_PTY_READ,
    TOOL_PTY_CLOSE,
    TOOL_PTY_LIST,
};

inline constexpr std::array<std::pair<std::string_view, std::string_view>, 41> TOOL_ALIAS_TABLE = {{
    // read family
    {TOOL_READ_FILE, TERMINAL_READ_FILE},
    {"view_file", TERMINAL_READ_FILE},
    {"get_file", TERMINAL_READ_FILE},
    {"read", TERMINAL_READ_FILE},
    // write family
    {TOOL_WRITE_FILE, TERMINAL_WRITE_FILE},
    {"create_file", TERMINAL_WRITE_FILE},
    {"write_to_file", TERMINAL_WRITE_FILE},
    {"save_file", TERMINAL_WRITE_FILE},
    {"write", TERMINAL_WRITE_FILE},
    // replace family
    {TOOL_REPLACE, TERMINAL_REPLACE},
    {"replace_file_content", TERMINAL_REPLACE},
    {"edit_file", TERMINAL_REPLACE},
    // run_command family
    {TOOL_RUN_COMMAND, TERMINAL_RUN_COMMAND},
    {"execute_command", TERMINAL_RUN_COMMAND},
    {"run", TERMINAL_RUN_COMMAND},
    {"exec", TERMINAL_RUN_COMMAND},
    {"bash", TERMINAL_RUN_COMMAND},
    {"sh", TERMINAL_RUN_COMMAND},
    {"cmd", TERMINAL_RUN_COMMAND},
    // grep family
    {TOOL_GREP_SEARCH, TERMINAL_GREP_SEARCH},
    {"grep", TERMINAL_GREP_SEARCH},
    {"search", TERMINAL_GREP_SEARCH},
    // glob family
    {TOOL_GLOB, TERMINAL_GLOB},
    {"find_files", TERMINAL_GLOB},
    {"glob_search", TERMINAL_GLOB},
    // sleep family
    {TOOL_SLEEP, TERMINAL_SLEEP},
    {"wait", TERMINAL_SLEEP},
    {"sleeptask", TERMINAL_SLEEP},
    {"waitseconds", TERMINAL_SLEEP},
    {"pause", TERMINAL_SLEEP},
    // verdict family
    {TOOL_LEAVE_VERDICT, TERMINAL_LEAVE_VERDICT},
    {"leaveVerdict", TERMINAL_LEAVE_VERDICT},
    {"leave_verdict_tool", TERMINAL_LEAVE_VERDICT},
    // pty family
    {"pty__spawn", TOOL_PTY_SPAWN},
    {"pty__write", TOOL_PTY_WRITE},
    {"pty__read", TOOL_PTY_READ},
    {"pty__close", TOOL_PTY_CLOSE},
    {"pty__list", TOOL_PTY_LIST},
    // pause / stop family
    {"stop_execution", TOOL_PAUSE_EXECUTION},
    {"abort_execution", TOOL_PAUSE_EXECUTION},
    {"pause_plan", TOOL_PAUSE_EXECUTION},
    // NOTE: placeholder check - count is 41 entries; see static_assert in cpp
}};

inline constexpr std::array<std::string_view, 2> LEAVE_VERDICT_NAME_SUFFIXES = {
    "__leave_verdict",
    "_leave_verdict",
};

bool is_canonical_tool_name(std::string_view name) noexcept;
std::optional<std::string_view> normalize_tool_alias(std::string_view name) noexcept;
std::string_view canonical_tool_spelling(std::string_view name) noexcept;
std::vector<std::string_view> tool_spellings_for(std::string_view canonical);
bool is_sleep_tool_name(std::string_view name) noexcept;
std::string fold_tool_spelling(std::string_view name);
bool is_sleep_tool_grammar_spelling(std::string_view name);
bool is_leave_verdict_tool_name(std::string_view name);

/// Derived table containing every canonical spelling plus every alias spelling
/// (union without duplicates). Used by harness and MCP name policy.
const std::vector<std::string_view>& builtin_tool_name_table();
bool is_builtin_tool_name(std::string_view name);

} // namespace marmel::tool_names

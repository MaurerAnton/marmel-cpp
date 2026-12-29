// SPDX-License-Identifier: AGPL-3.0-only
// Single owner of one-line human tool-argument previews and sleep-duration
// extraction/clamping shared across harness, orchestrator, and UI.
// Rust origin: src/tool_args.rs.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "marmel/json.hpp"

namespace marmel::tool_args {

inline constexpr std::uint64_t SLEEP_DEFAULT_SECS = 5;
inline constexpr std::uint64_t SLEEP_MIN_SECS = 1;
inline constexpr std::uint64_t SLEEP_MAX_SECS = 300;
static_assert(SLEEP_MIN_SECS <= SLEEP_DEFAULT_SECS && SLEEP_DEFAULT_SECS <= SLEEP_MAX_SECS);

std::string preview_tool_args(std::string_view name, const Json& args);
std::string preview_tool_call(std::string_view name, const Json& args);
std::string full_tool_args(std::string_view name, const Json& args);
std::string_view search_pattern(const Json& args);
std::uint64_t sleep_duration_secs(const Json& args);

} // namespace marmel::tool_args

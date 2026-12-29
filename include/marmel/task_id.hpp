// SPDX-License-Identifier: AGPL-3.0-only
// Canonical task-identifier normalization and validation.
// Rust origin: src/task_id.rs.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace marmel::task_id {

inline constexpr std::size_t MAX_TASK_ID_LEN = 64;

enum class TaskIdErrorKind {
    Empty,
    TooLong,
    PathSeparator,
    DotDotSegment,
    LeadingDot,
    TrailingDot,
    Whitespace,
    ControlCharacter,
    NonAscii,
    DisallowedCharacter,
};

struct TaskIdError {
    TaskIdErrorKind kind = TaskIdErrorKind::Empty;
    std::size_t len = 0;
    std::size_t max = MAX_TASK_ID_LEN;
    char32_t ch = 0;

    std::string message() const;
    bool operator==(const TaskIdError& o) const = default;
};

struct TaskIdValidationResult {
    std::optional<std::string_view> ok;
    std::optional<TaskIdError> err;
    bool is_ok() const noexcept { return ok.has_value(); }
};

/// Borrowed, allocation-free normalization: trims whitespace, strips
/// [, ], (, ), ", ' decoration from both ends, then trims whitespace again.
std::string_view normalize_task_id_ref(std::string_view raw) noexcept;

/// Owned normalization returning nullopt when empty after normalization.
std::optional<std::string> normalize_task_id(std::string_view raw);

/// Validate a task id before building any on-disk path from it.
/// Never sanitizes or repairs the input.
TaskIdValidationResult validate_task_id(std::string_view id);

/// Owned counterpart returning either the validated string or TaskIdError.
std::optional<std::string> validate_task_id_owned(std::string_view id, TaskIdError* err_out = nullptr);

} // namespace marmel::task_id

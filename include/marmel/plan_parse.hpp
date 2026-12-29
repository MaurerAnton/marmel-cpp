// SPDX-License-Identifier: AGPL-3.0-only
// Single owner of the execution-plan task-line grammar, checkbox check-off
// rewriter, validation directive parser, and role-hint extractor.
// Rust origin: src/plan_parse.rs.
#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace marmel::plan_parse {

enum class CheckboxState {
    Unchecked,
    Checked,
};

enum class ValidationDirective {
    Auto,
    Validate,
    NoValidate,
};

inline constexpr std::array<std::string_view, 2> VALIDATION_DIRECTIVES = {
    "validate",
    "no-validate",
};

ValidationDirective parse_validation_directive(std::string_view token);
inline bool is_auto(ValidationDirective d) noexcept { return d == ValidationDirective::Auto; }

struct TaskLine {
    CheckboxState checkbox = CheckboxState::Unchecked;
    std::optional<std::string> task_id;
    std::pair<std::size_t, std::size_t> checkbox_span{0, 0};
    std::optional<std::pair<std::size_t, std::size_t>> id_span;
    std::string description;
    std::string description_body;
    std::optional<std::string> role_hint;
    ValidationDirective validation_directive = ValidationDirective::Auto;
    std::size_t line_number = 0;
    std::string raw;

    bool is_pending() const noexcept { return checkbox == CheckboxState::Unchecked; }
    bool is_completed() const noexcept { return checkbox == CheckboxState::Checked; }
    std::string_view description_without_role_hint() const noexcept { return description_body; }
    std::optional<std::string> checked_line() const;

    bool operator==(const TaskLine& o) const = default;
};

bool is_task_id_token(std::string_view raw);
std::optional<std::string> find_task_id_token(std::string_view text);
bool task_id_eq(std::string_view a, std::string_view b);

std::optional<TaskLine> parse_task_line(std::string_view line);
std::optional<TaskLine> parse_task_line_at(std::string_view line, std::size_t line_number);
std::vector<TaskLine> parse_tasks(std::string_view text);

std::vector<std::string> unchecked_task_ids(std::string_view text);
std::vector<std::string> all_task_ids(std::string_view text);
std::vector<TaskLine> pending_lines(std::string_view text);
std::vector<TaskLine> completed_lines(std::string_view text);

std::optional<TaskLine> find_task_line(std::string_view text, std::string_view task_id);
bool is_pending_task(std::string_view text, std::string_view task_id);
bool is_checked_task(std::string_view text, std::string_view task_id);
std::optional<std::size_t> first_unchecked_line_index(std::string_view text);

std::optional<std::string> check_off_line(std::string_view line, std::string_view task_id);
std::pair<std::string, bool> check_off_content(std::string_view content, std::string_view task_id);
std::string normalize_newlines(std::string_view text);

std::optional<std::string> task_id_of_line(std::string_view line);
bool line_matches_task_id(std::string_view line, std::string_view task_id);
bool has_unchecked_box(std::string_view text);
bool has_checked_box(std::string_view text);
std::string_view strip_list_marker(std::string_view line);

std::pair<std::string, std::optional<std::string>> split_role_hint(std::string_view description);
std::pair<std::string, ValidationDirective> split_validation_directive(std::string_view description);

/// Closed built-in role archetype predicate shared with agents::Agent::from_str.
bool is_known_role_archetype(std::string_view token);

} // namespace marmel::plan_parse

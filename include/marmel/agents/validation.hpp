// SPDX-License-Identifier: AGPL-3.0-only
// Automated validator loop, Strategic Plan Auditor, validation-brief probing,
// and leave_verdict parsing.
// Rust origin: src/agents/validation.rs.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/json.hpp"
#include "marmel/task_id.hpp"

namespace marmel::agents::validation {

enum class ValidationOutcomeKind {
    Approved,
    Rejected,
    Aborted,
};

struct ValidationOutcome {
    ValidationOutcomeKind kind = ValidationOutcomeKind::Rejected;
    std::string text; // comments for Approved, critique for Rejected

    bool is_approved() const noexcept { return kind == ValidationOutcomeKind::Approved; }
    std::optional<std::string_view> critique() const noexcept {
        return kind == ValidationOutcomeKind::Rejected ? std::optional<std::string_view>(text) : std::nullopt;
    }
    bool operator==(const ValidationOutcome& o) const = default;
};

enum class PlanAuditOutcomeKind {
    Approved,
    Rejected,
    Inconclusive,
};

struct PlanAuditOutcome {
    PlanAuditOutcomeKind kind = PlanAuditOutcomeKind::Inconclusive;
    std::string text; // comments / critique / reason
    bool operator==(const PlanAuditOutcome& o) const = default;
};

enum class ValidationBriefKind {
    InvalidTaskId,
    Absent,
    Blank,
    Unreadable,
    Present,
};

struct ValidationBrief {
    ValidationBriefKind kind = ValidationBriefKind::Absent;
    std::optional<std::filesystem::path> path;
    std::string text;
    std::string error;
    std::optional<task_id::TaskIdError> id_error;

    bool is_absent() const noexcept { return kind == ValidationBriefKind::Absent; }
};

bool is_leave_verdict_tool(std::string_view name);
std::optional<ValidationOutcome> parse_leave_verdict_args(const Json& args);

std::filesystem::path validation_prompts_dir();
ValidationBrief probe_validation_brief(const std::filesystem::path& prompts_dir,
                                       std::string_view raw_task_id);
ValidationBrief probe_validation_brief_for_task(std::string_view raw_task_id);
bool has_validation_skip_record(const std::filesystem::path& prompts_dir,
                                std::string_view raw_task_id);

/// Run the Strategic Plan Auditor against `plan_markdown`.
/// Throws std::runtime_error on transport/cancellation errors (strict abort semantics).
PlanAuditOutcome run_plan_validation(std::string_view plan_markdown,
                                     const config::Config& cfg,
                                     const async::CancelToken& token);

/// Run independent Validator verification of a specialist's deliverable.
ValidationOutcome run_automated_validation(Agent target_agent,
                                           const IsolatedContext& ctx,
                                           std::string_view deliverable_text,
                                           const config::Config& cfg,
                                           const async::CancelToken& token,
                                           std::size_t round_index = 1);

} // namespace marmel::agents::validation

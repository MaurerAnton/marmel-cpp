// SPDX-License-Identifier: AGPL-3.0-only
// Context engine: BPE/cl100k-style token counting, tool-schema budget charging,
// 80% rebirth advisory, 90%->70% compaction, tool_call/tool pairing repair, and
// forced rebirth checkpointing.
// Rust origin: src/manager/context.rs.
#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/harness/common.hpp"
#include "marmel/tool_names.hpp"
#include "marmel/types.hpp"

namespace marmel::manager {

inline constexpr std::string_view ABORTED_TOOL_RESULT = "(aborted)";
inline constexpr std::string_view REBIRTH_CHECKPOINT_PREFIX =
    "(SYSTEM: REBIRTH CHECKPOINT. The previous turn-by-turn history has been compacted. Summarized progress: ";
inline constexpr std::string_view REBIRTH_ADVISORY_MESSAGE =
    "(SYSTEM: CONTEXT BUDGET ADVISORY. You have reached 80% of your context budget. You should summarize your progress, key findings, and immediate next steps, then invoke the 'rebirth' tool with your summary before forced context compaction occurs. IMPORTANT: To prevent repeating work, your summary MUST preserve all vital operational state—such as active file paths, exact line numbers or byte offsets reached (e.g. in read_file), intermediate discoveries, and precise next steps so you resume seamlessly without starting over from the beginning.)";

inline constexpr double REBIRTH_ADVISORY_TRIGGER_RATIO = 0.80;
inline constexpr double COMPACTION_TRIGGER_RATIO = 0.90;
inline constexpr double COMPACTION_TARGET_RATIO = 0.70;
inline constexpr std::size_t TOOL_DEF_FRAMING_TOKENS = 8;

inline constexpr std::array<std::string_view, 11> MANAGER_TOOL_NAMES = {
    tool_names::TOOL_DELEGATE_TASK,
    tool_names::TOOL_CREATE_PLAN,
    tool_names::TOOL_ARCHIVE_PLAN,
    tool_names::TOOL_PAUSE_SUBAGENT,
    tool_names::TOOL_RESUME_SUBAGENT,
    tool_names::TOOL_READ_FILE,
    tool_names::TOOL_GREP_SEARCH,
    tool_names::TOOL_GLOB,
    tool_names::TOOL_REBIRTH,
    tool_names::TOOL_SLEEP,
    tool_names::TOOL_REPLY_TO_ARBITRATOR,
};

std::size_t count_text_tokens(std::string_view text);
std::size_t count_tokens(const std::vector<types::Message>& messages);
std::size_t count_assistant_tokens(std::optional<std::string_view> content,
                                   std::optional<std::string_view> reasoning,
                                   const std::vector<types::ToolCall>& tool_calls);
std::size_t tools_tokens(const std::vector<types::ToolDef>& tools);
std::size_t request_tokens(const std::vector<types::Message>& messages,
                           const std::vector<types::ToolDef>& tools);

std::size_t rebirth_advisory_threshold(std::size_t max_context_tokens) noexcept;
std::size_t compaction_threshold(std::size_t max_context_tokens) noexcept;
std::size_t compaction_target(std::size_t max_context_tokens) noexcept;

std::vector<types::ToolDef> manager_wire_tools(const std::vector<std::string>& mcp_servers);

inline constexpr std::array<std::string_view, 5> INJECTED_ADVISORY_PREFIXES = {
    "(SYSTEM: CONTEXT BUDGET ADVISORY",
    "(SYSTEM: CONTEXT LIMIT EXCEEDED",
    "(SYSTEM: Rebirth checkpoint accepted",
    "(SYSTEM: REBIRTH CHECKPOINT. The previous turn-by-turn history has been compacted. Summarized progress: ",
    "(SYSTEM: SESSION RESTORED",
};

bool is_injected_advisory(std::string_view content) noexcept;

/// Prune `role:"tool"` messages whose `tool_call_id` has no preceding assistant tool_call.
std::vector<types::Message> prune_orphan_tool_messages(std::vector<types::Message> messages);

/// Repair assistant tool_calls <-> role:"tool" pairing bidirectionally:
/// prunes orphan tool results and synthesizes "(aborted)" for unmatched tool_call_ids.
std::vector<types::Message> repair_tool_call_pairs(std::vector<types::Message> messages);

/// Compute the index past the pinned prefix (0, 1, or 2 for [system, user]).
std::size_t pinned_prefix_end(const std::vector<types::Message>& messages) noexcept;

enum class CompactionOutcomeKind {
    NotNeeded,
    Compacted,
    TargetUnreachable,
};

struct CompactionOutcome {
    CompactionOutcomeKind kind = CompactionOutcomeKind::NotNeeded;
    std::size_t before_tokens = 0;
    std::size_t after_tokens = 0;
    std::size_t removed_messages = 0;
};

class ContextEngine {
public:
    explicit ContextEngine(std::size_t max_context_tokens,
                           std::shared_ptr<harness::HarnessStats> stats = nullptr);

    void set_system_prompt(std::string prompt);
    void set_goal(std::string goal);
    void set_tools(std::vector<types::ToolDef> tools);
    void set_stats(std::shared_ptr<harness::HarnessStats> stats);

    void push(types::Message msg);
    void append(types::Message msg) { push(std::move(msg)); }
    void replace_last(types::Message msg);
    void install_restored_messages(std::vector<types::Message> messages);

    const std::vector<types::Message>& messages() const noexcept { return messages_; }
    std::vector<types::Message>& messages_mut() noexcept { return messages_; }
    const std::vector<types::ToolDef>& tools() const noexcept { return tools_; }
    std::size_t max_context_tokens() const noexcept { return max_context_tokens_; }
    std::size_t tool_schema_tokens() const noexcept { return tool_schema_tokens_; }
    void set_tool_schema_tokens(std::size_t tokens) noexcept { tool_schema_tokens_ = tokens; }
    std::size_t consecutive_rebirths() const noexcept { return consecutive_rebirths_; }
    void set_consecutive_rebirths(std::size_t count) noexcept { consecutive_rebirths_ = count; }
    void set_advisory_emitted(bool v) noexcept { advisory_emitted_ = v; }
    std::size_t pinned_prefix_end() const noexcept;

    std::size_t token_count() const;
    std::size_t request_token_count() const;
    double utilization_ratio() const;

    bool should_advise_rebirth() const;
    bool inject_rebirth_advisory_if_needed();
    bool should_compact() const;
    CompactionOutcome compact_if_needed();
    CompactionOutcome compact_now();

    /// Collapse transcript to pinned system prompt, goal, last genuine user
    /// instruction (if distinct from goal), and REBIRTH CHECKPOINT summary.
    void perform_rebirth(std::string_view summary);

    /// Byte-length witness of messages[0] and messages[1] for session restore validation.
    std::optional<std::pair<std::size_t, std::size_t>> pin_witness() const;

    std::size_t pin_setter_call_count() const noexcept { return pin_setter_calls_; }
    bool advisory_emitted() const noexcept { return advisory_emitted_; }
    void reset_advisory_flag() noexcept { advisory_emitted_ = false; }

private:
    std::size_t max_context_tokens_ = 8192;
    std::vector<types::Message> messages_;
    std::vector<types::ToolDef> tools_;
    std::shared_ptr<harness::HarnessStats> stats_;
    std::size_t tool_schema_tokens_ = 0;
    std::size_t consecutive_rebirths_ = 0;
    bool advisory_emitted_ = false;
    std::size_t pin_setter_calls_ = 0;
};

class ContextEngineFactory {
public:
    explicit ContextEngineFactory(std::size_t max_context_tokens,
                                  std::shared_ptr<harness::HarnessStats> stats = nullptr)
        : max_context_tokens_(max_context_tokens), stats_(std::move(stats)) {}

    ContextEngine manager_context(std::string system_prompt, std::string goal) const;
    ContextEngine specialist_context(std::string role_system_prompt, std::string brief) const;

private:
    std::size_t max_context_tokens_ = 8192;
    std::shared_ptr<harness::HarnessStats> stats_;
};

} // namespace marmel::manager

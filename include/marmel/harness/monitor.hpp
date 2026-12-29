// SPDX-License-Identifier: AGPL-3.0-only
// Resilience loop monitor: XML tool rescue, semantic tool repetition/cycle
// detection, rolling text-repetition breaker, code-block helper, and orphan
// tool-message pruning.
// Rust origin: src/harness/monitor/{mod,common,code,repetition,xml}.rs.
#pragma once

#include <cstddef>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/config.hpp"
#include "marmel/harness/common.hpp"
#include "marmel/json.hpp"
#include "marmel/types.hpp"

namespace marmel::harness::monitor {

enum class Intervention {
    None,
    Block,
    Cut,
};

struct ToolCallRecord {
    std::string name;
    Json arguments;

    ToolCallRecord() = default;
    ToolCallRecord(std::string n, Json a) : name(std::move(n)), arguments(std::move(a)) {}
};

/// Semantic JSON equality ignoring key order and pagination metadata fields.
bool semantic_json_eq(const Json& a, const Json& b);

/// Strip/detect fenced code blocks so XML rescue ignores examples inside code fences.
struct CodeSpan {
    std::size_t start = 0;
    std::size_t end = 0;
};
std::vector<CodeSpan> find_fenced_code_spans(std::string_view text);
bool index_inside_code_fence(std::size_t idx, const std::vector<CodeSpan>& spans);

/// Plain-text XML tool call rescue (supports <tool_call>, <function=...>,
/// <parameter=...>, tag attributes, argument aliases, and JSON-in-XML).
class XMLToolRescue {
public:
    XMLToolRescue() = default;
    explicit XMLToolRescue(std::shared_ptr<HarnessStats> stats) : stats_(std::move(stats)) {}

    std::vector<types::ToolCall> rescue(std::string_view text) const;

private:
    std::shared_ptr<HarnessStats> stats_;
};

/// Rolling 50-call semantic tool repetition & alternating-cycle detector.
class ToolRepetitionDetector {
public:
    static constexpr std::size_t MAX_HISTORY = 50;

    explicit ToolRepetitionDetector(std::size_t threshold = 5);

    Intervention evaluate(ToolCallRecord record);
    std::size_t len() const noexcept { return buffer_.size(); }
    std::size_t threshold() const noexcept { return threshold_; }
    const std::deque<ToolCallRecord>& buffer() const noexcept { return buffer_; }

private:
    std::size_t threshold_ = 5;
    std::deque<ToolCallRecord> buffer_;
};

/// Rolling 16384-char streamed assistant output text repetition detector.
class RepetitionDetector {
public:
    static constexpr std::size_t BUFFER_CAP_CHARS = 16384;

    RepetitionDetector(std::size_t threshold = 5, std::size_t min_len = 5);

    void push(std::string_view chunk);
    bool is_repeating() const;
    void clear();

    std::size_t threshold() const noexcept { return threshold_; }
    std::size_t min_len() const noexcept { return min_len_; }
    const std::string& buffer() const noexcept { return buffer_; }

private:
    std::size_t threshold_ = 5;
    std::size_t min_len_ = 5;
    std::string buffer_;
};

/// Prune orphaned `role:"tool"` messages lacking a matching assistant tool_call_id.
std::vector<types::Message> prune_orphan_tool_messages(std::vector<types::Message> messages);

/// Composed resilience monitor binding XML rescue, tool repetition, and text repetition.
class HarnessMonitor {
public:
    HarnessMonitor(std::shared_ptr<HarnessStats> stats, const config::MonitoringConfig& monitoring);
    explicit HarnessMonitor(std::shared_ptr<HarnessStats> stats);
    static HarnessMonitor with_new_stats();

    std::vector<types::ToolCall> rescue_xml(std::string_view text) const;
    Intervention observe_tool(std::string_view name, const Json& arguments);
    std::optional<std::string> intervention_error(Intervention intervention) const;
    bool feed_text(std::string_view chunk);
    void reset_text_break() noexcept { repetition_fired_ = false; }

    std::size_t tool_buffer_len() const noexcept { return tool_rep_.len(); }
    const std::shared_ptr<HarnessStats>& stats() const noexcept { return stats_; }
    RepetitionDetector& text_detector() noexcept { return text_rep_; }

private:
    XMLToolRescue xml_;
    ToolRepetitionDetector tool_rep_;
    RepetitionDetector text_rep_;
    std::shared_ptr<HarnessStats> stats_;
    bool repetition_fired_ = false;
};

} // namespace marmel::harness::monitor

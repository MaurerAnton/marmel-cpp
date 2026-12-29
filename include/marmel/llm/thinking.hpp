// SPDX-License-Identifier: AGPL-3.0-only
// Streaming ThinkingDemuxer (<think>, [thinking], <thought>), one-turn recovery
// request builder with provider-range clamping, and empty-production NudgePolicy.
// Rust origin: src/llm/thinking.rs.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/types.hpp"

namespace marmel::llm {

enum class DeltaKind {
    Content,
    Thinking,
};

struct RecoveryAdjustment {
    float frequency_penalty_delta = 0.5f;
    float temperature_delta = 0.1f;

    bool operator==(const RecoveryAdjustment& o) const = default;
};

inline constexpr float MIN_TEMPERATURE = 0.0f;
inline constexpr float MAX_TEMPERATURE = 2.0f;
inline constexpr float MIN_PENALTY = -2.0f;
inline constexpr float MAX_PENALTY = 2.0f;
inline constexpr float MIN_TOP_P = 0.0f;
inline constexpr float MAX_TOP_P = 1.0f;

class ThinkingDemuxer {
public:
    ThinkingDemuxer() = default;
    explicit ThinkingDemuxer(bool preserve_thinking) : preserve_thinking_(preserve_thinking) {}

    static ThinkingDemuxer with_preserve(bool preserve_thinking) {
        return ThinkingDemuxer(preserve_thinking);
    }

    DeltaKind push(std::string_view delta);
    DeltaKind push_delta(std::string_view delta,
                         const std::function<void(DeltaKind, std::string_view)>& emit);
    void finish_delta(const std::function<void(DeltaKind, std::string_view)>& emit);
    void finish();

    bool is_in_thinking() const noexcept { return in_thinking_; }
    const std::string& content() const noexcept { return content_; }
    const std::string& thinking() const noexcept { return thinking_; }

    types::Message into_message() &&;
    void demux_all(std::string_view raw);

private:
    void append(std::string_view s, bool thinking);
    DeltaKind current_kind() const noexcept {
        return in_thinking_ ? DeltaKind::Thinking : DeltaKind::Content;
    }

    std::string content_;
    std::string thinking_;
    bool in_thinking_ = false;
    std::string pending_;
    bool preserve_thinking_ = false;
};

ThinkingDemuxer demux_stream(std::string_view raw);

enum class ClampReason {
    BelowRange,
    AboveRange,
    NotFinite,
};

std::string_view clamp_reason_label(ClampReason reason) noexcept;

struct RecoveryClamp {
    std::string_view param;
    float requested = 0.0f;
    float applied = 0.0f;
    std::pair<float, float> valid_range{0.0f, 0.0f};
    ClampReason reason = ClampReason::BelowRange;

    std::string label() const;
    bool operator==(const RecoveryClamp& o) const = default;
};

struct RecoveryOutcome {
    types::ChatRequest request;
    std::vector<RecoveryClamp> clamps;

    void log_clamps() const;
};

types::ChatRequest apply_recovery(const types::ChatRequest& req, RecoveryAdjustment adj = {});
RecoveryOutcome apply_recovery_report(const types::ChatRequest& req, RecoveryAdjustment adj = {});

class NudgePolicy {
public:
    NudgePolicy(std::uint32_t max_attempts = 3, std::string nudge_text = "?")
        : max_attempts_(max_attempts), nudge_text_(std::move(nudge_text)) {}

    bool should_nudge(std::uint32_t attempts_used) const noexcept {
        return attempts_used < max_attempts_;
    }

    std::vector<types::Message> nudge(std::vector<types::Message> messages) const;
    std::uint32_t max_attempts() const noexcept { return max_attempts_; }

private:
    std::uint32_t max_attempts_ = 3;
    std::string nudge_text_ = "?";
};

} // namespace marmel::llm

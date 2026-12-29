// SPDX-License-Identifier: AGPL-3.0-only
// Streaming ThinkingDemuxer, one-turn recovery request builder with provider-range
// clamping, and empty-production NudgePolicy.
// Rust origin: src/llm/thinking.rs.

#include "marmel/llm/thinking.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <sstream>

#include "marmel/async_util.hpp"
#include "marmel/text_util.hpp"

namespace marmel::llm {

namespace {

inline constexpr float DEFAULT_TEMPERATURE = 0.7f;
inline constexpr float DEFAULT_FREQUENCY_PENALTY = 0.0f;

inline constexpr std::array<std::pair<std::string_view, std::string_view>, 4> TAG_PAIRS = {{
    {"<think>", "</think>"},
    {"[thinking]", "[/thinking]"},
    {"<thought>", "</thought>"},
    {"<|thought|>", "<|/thought|>"},
}};

std::optional<std::size_t> partial_prefix_split(std::string_view buf, std::string_view tag) {
    if (tag.size() <= 1 || buf.empty()) return std::nullopt;
    std::size_t bl = buf.size();
    std::size_t tl = tag.size();
    std::size_t start = (bl > (tl - 1)) ? (bl - (tl - 1)) : 0;
    for (std::size_t i = bl; i > start; --i) {
        std::size_t idx = i - 1;
        if (!text_util::is_char_boundary(buf, idx)) continue;
        std::string_view suffix = buf.substr(idx);
        if (!suffix.empty() && tag.size() > suffix.size() &&
            tag.compare(0, suffix.size(), suffix) == 0) {
            return idx;
        }
    }
    return std::nullopt;
}

std::optional<float> clamp_param(std::string_view param,
                                 std::optional<float> value,
                                 std::pair<float, float> range,
                                 std::vector<RecoveryClamp>& clamps) {
    if (!value.has_value()) return std::nullopt;
    float requested = *value;
    auto [min_v, max_v] = range;
    float applied = requested;
    std::optional<ClampReason> reason;
    if (!std::isfinite(requested)) {
        applied = min_v;
        reason = ClampReason::NotFinite;
    } else if (requested < min_v) {
        applied = min_v;
        reason = ClampReason::BelowRange;
    } else if (requested > max_v) {
        applied = max_v;
        reason = ClampReason::AboveRange;
    }
    if (reason.has_value()) {
        clamps.push_back(RecoveryClamp{param, requested, applied, range, *reason});
    }
    return applied;
}

} // namespace

void ThinkingDemuxer::append(std::string_view s, bool thinking) {
    if (s.empty()) return;
    if (thinking) {
        thinking_.append(s);
        if (preserve_thinking_) {
            content_.append(s);
        }
    } else {
        content_.append(s);
    }
}

DeltaKind ThinkingDemuxer::push(std::string_view delta) {
    return push_delta(delta, nullptr);
}

DeltaKind ThinkingDemuxer::push_delta(
    std::string_view delta,
    const std::function<void(DeltaKind, std::string_view)>& emit) {
    if (delta.empty()) return current_kind();
    pending_.append(delta);

    DeltaKind kind = current_kind();
    while (true) {
        std::optional<std::pair<std::size_t, std::string_view>> found;
        for (const auto& [open, close] : TAG_PAIRS) {
            std::string_view needle = in_thinking_ ? close : open;
            std::size_t pos = pending_.find(needle);
            if (pos != std::string::npos) {
                if (!found || pos < found->first) {
                    found = {pos, needle};
                }
            }
        }

        if (found.has_value()) {
            auto [idx, tag] = *found;
            if (idx > 0) {
                std::string pre = pending_.substr(0, idx);
                append(pre, in_thinking_);
                if (emit) emit(current_kind(), pre);
            }
            if (preserve_thinking_) {
                content_.append(tag);
            }
            in_thinking_ = !in_thinking_;
            kind = current_kind();
            pending_.erase(0, idx + tag.size());
        } else {
            std::optional<std::size_t> min_split;
            for (const auto& [open, close] : TAG_PAIRS) {
                std::string_view tag = in_thinking_ ? close : open;
                if (auto sp = partial_prefix_split(pending_, tag)) {
                    if (!min_split || *sp < *min_split) {
                        min_split = *sp;
                    }
                }
            }
            if (min_split.has_value()) {
                if (*min_split > 0) {
                    std::string committed = pending_.substr(0, *min_split);
                    append(committed, in_thinking_);
                    if (emit) emit(current_kind(), committed);
                    pending_.erase(0, *min_split);
                }
            } else {
                if (!pending_.empty()) {
                    std::string committed = std::move(pending_);
                    pending_.clear();
                    append(committed, in_thinking_);
                    if (emit) emit(current_kind(), committed);
                }
            }
            return kind;
        }
    }
}

void ThinkingDemuxer::finish_delta(
    const std::function<void(DeltaKind, std::string_view)>& emit) {
    if (!pending_.empty()) {
        std::string committed = std::move(pending_);
        pending_.clear();
        append(committed, in_thinking_);
        if (emit) emit(current_kind(), committed);
    }
}

void ThinkingDemuxer::finish() {
    finish_delta(nullptr);
}

types::Message ThinkingDemuxer::into_message() && {
    std::optional<std::string> c;
    if (!content_.empty()) c = std::move(content_);
    std::optional<std::string> r;
    if (!thinking_.empty()) r = std::move(thinking_);
    return types::Message::assistant(std::move(c), std::move(r), {});
}

void ThinkingDemuxer::demux_all(std::string_view raw) {
    (void)push(raw);
    finish();
}

ThinkingDemuxer demux_stream(std::string_view raw) {
    ThinkingDemuxer d;
    d.demux_all(raw);
    return d;
}

std::string_view clamp_reason_label(ClampReason reason) noexcept {
    switch (reason) {
        case ClampReason::BelowRange: return "below-range";
        case ClampReason::AboveRange: return "above-range";
        case ClampReason::NotFinite: return "not-finite";
    }
    return "unknown";
}

std::string RecoveryClamp::label() const {
    std::ostringstream oss;
    oss << param << " clamped (" << clamp_reason_label(reason) << "): "
        << requested << " -> " << applied << " [" << valid_range.first
        << ", " << valid_range.second << "]";
    return oss.str();
}

void RecoveryOutcome::log_clamps() const {
    for (const auto& c : clamps) {
        async::log_warn("llm::thinking", "recovery parameter clamp: " + c.label());
    }
}

RecoveryOutcome apply_recovery_report(const types::ChatRequest& req, RecoveryAdjustment adj) {
    types::ChatRequest out = req;
    std::vector<RecoveryClamp> clamps;

    out.enable_thinking = false;
    float base_fp = req.frequency_penalty.value_or(DEFAULT_FREQUENCY_PENALTY);
    float base_temp = req.temperature.value_or(DEFAULT_TEMPERATURE);

    out.frequency_penalty = clamp_param(
        "frequency_penalty", base_fp + adj.frequency_penalty_delta,
        {MIN_PENALTY, MAX_PENALTY}, clamps);
    out.temperature = clamp_param(
        "temperature", base_temp + adj.temperature_delta,
        {MIN_TEMPERATURE, MAX_TEMPERATURE}, clamps);
    out.top_p = clamp_param("top_p", out.top_p, {MIN_TOP_P, MAX_TOP_P}, clamps);
    out.presence_penalty = clamp_param(
        "presence_penalty", out.presence_penalty, {MIN_PENALTY, MAX_PENALTY}, clamps);

    return RecoveryOutcome{std::move(out), std::move(clamps)};
}

types::ChatRequest apply_recovery(const types::ChatRequest& req, RecoveryAdjustment adj) {
    auto outcome = apply_recovery_report(req, adj);
    outcome.log_clamps();
    return std::move(outcome.request);
}

std::vector<types::Message> NudgePolicy::nudge(std::vector<types::Message> messages) const {
    messages.push_back(types::Message::user(nudge_text_));
    return messages;
}

} // namespace marmel::llm

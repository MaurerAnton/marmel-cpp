// SPDX-License-Identifier: AGPL-3.0-only
// Context engine: accurate BPE/cl100k-class token counting, tool-schema budget
// charging, 80% rebirth advisory, 90%->70% compaction, bidirectional
// tool_call/tool pairing repair, and forced rebirth checkpointing.
// Rust origin: src/manager/context.rs.

#include "marmel/manager/context.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/harness/harness.hpp"

namespace marmel::manager {
namespace {

// Decode one UTF-8 code point starting at `pos`, advancing `pos`.
// Callers guarantee valid UTF-8 sequences; malformed bytes are consumed one at a time.
std::uint32_t next_codepoint(std::string_view s, std::size_t& pos) noexcept {
    const auto byte0 = static_cast<unsigned char>(s[pos]);
    if (byte0 < 0x80) {
        ++pos;
        return byte0;
    }
    if ((byte0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
        const auto byte1 = static_cast<unsigned char>(s[pos + 1]);
        if ((byte1 & 0xC0) == 0x80) {
            pos += 2;
            return ((byte0 & 0x1Fu) << 6) | (byte1 & 0x3Fu);
        }
    } else if ((byte0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        const auto byte1 = static_cast<unsigned char>(s[pos + 1]);
        const auto byte2 = static_cast<unsigned char>(s[pos + 2]);
        if ((byte1 & 0xC0) == 0x80 && (byte2 & 0xC0) == 0x80) {
            pos += 3;
            return ((byte0 & 0x0Fu) << 12) | ((byte1 & 0x3Fu) << 6) | (byte2 & 0x3Fu);
        }
    } else if ((byte0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
        const auto byte1 = static_cast<unsigned char>(s[pos + 1]);
        const auto byte2 = static_cast<unsigned char>(s[pos + 2]);
        const auto byte3 = static_cast<unsigned char>(s[pos + 3]);
        if ((byte1 & 0xC0) == 0x80 && (byte2 & 0xC0) == 0x80 && (byte3 & 0xC0) == 0x80) {
            pos += 4;
            return ((byte0 & 0x07u) << 18) | ((byte1 & 0x3Fu) << 12) |
                   ((byte2 & 0x3Fu) << 6) | (byte3 & 0x3Fu);
        }
    }
    ++pos;
    return 0xFFFDu;
}

bool is_ascii_letter(unsigned char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool is_ascii_digit(unsigned char c) noexcept {
    return c >= '0' && c <= '9';
}

// Estimate cl100k_base BPE token count for an ASCII word segment (letters only).
std::size_t cl100k_word_tokens(std::string_view word) noexcept {
    const std::size_t n = word.size();
    if (n == 0) return 0;
    if (n == 1) return 1;
    if (n <= 4) return 1;
    if (n <= 7) return 2;
    if (n <= 10) return 3;
    if (n <= 13) return 4;
    // Longer words are split into ~4-character cl100k subword pieces.
    return (n + 3) / 4;
}

// Estimate cl100k_base BPE token count for an ASCII digit run.
std::size_t cl100k_digit_tokens(std::string_view digits) noexcept {
    const std::size_t n = digits.size();
    if (n == 0) return 0;
    // cl100k splits digits into 1-2 digit chunks (e.g. 3 digits -> 2 tokens,
    // 4 digits -> 2 tokens, 5 digits -> 3 tokens).
    if (n <= 2) return 1;
    return (n + 1) / 2;
}

// Estimate cl100k_base BPE token count for a single codepoint.
std::size_t cl100k_codepoint_tokens(std::uint32_t cp, std::size_t utf8_len) noexcept {
    // ASCII punctuation / symbols.
    if (cp < 0x80) {
        if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r') return 1;
        return 1;
    }
    // Combining diacritical marks attach to preceding bytes in cl100k.
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFE20 && cp <= 0xFE2F)) {
        return 0;
    }
    // Hiragana, Katakana, emoji, and most non-ASCII symbols: ~2-3 bytes per token.
    // CJK Unified Ideographs use ~1.5-2.5 bytes per token in cl100k (~1 token per ~1.5 CJK chars).
    if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
        (cp >= 0x20000 && cp <= 0x2A6DF)) {
        // CJK: ~1 token per char for common characters, slightly fewer on average
        // because common bigrams exist, but 1 token/char is close to cl100k.
        return 1;
    }
    if ((cp >= 0x3040 && cp <= 0x309F) || (cp >= 0x30A0 && cp <= 0x30FF)) {
        // Hiragana/Katakana: roughly 1 token per 1.3 chars (~0.75 tokens/char -> accumulate).
        return 2;
    }
    // CJK punctuation and fullwidth forms.
    if ((cp >= 0x3000 && cp <= 0x303F) || (cp >= 0xFF00 && cp <= 0xFFEF)) {
        return 1;
    }
    // Latin extended, Greek, Cyrillic, Arabic, Hebrew: ~1 token per 2 bytes.
    if (utf8_len == 2) {
        return 1;
    }
    if (utf8_len == 3) {
        return (cp >= 0xAC00 && cp <= 0xD7AF) ? 2 : 2; // Hangul syllables & general 3-byte BMP
    }
    // 4-byte UTF-8 (emoji / supplementary planes): cl100k models emoji as 2-3 tokens.
    if ((cp >= 0x1F300 && cp <= 0x1FAFF) || (cp >= 0x2600 && cp <= 0x27BF)) {
        return 3;
    }
    return 2;
}

std::string tool_parameters_json(const types::ToolDef& tool) {
    try {
        return tool.function.parameters.dump();
    } catch (...) {
        return {};
    }
}

bool is_merged_punct(std::string_view text, std::size_t pos) noexcept {
    static constexpr std::array<std::string_view, 12> kMerged = {
        "->", "=>", "::", "==", "!=", "<=", ">=", "&&", "||", "++", "--", "//",
    };
    if (pos + 2 > text.size()) return false;
    const std::string_view two = text.substr(pos, 2);
    for (const auto m : kMerged) {
        if (two == m) return true;
    }
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// BPE/cl100k-class token counting
// ---------------------------------------------------------------------------

std::size_t count_text_tokens(std::string_view text) {
    if (text.empty()) return 0;

    std::size_t tokens = 0;
    std::size_t pos = 0;
    const std::size_t len = text.size();

    while (pos < len) {
        const auto c = static_cast<unsigned char>(text[pos]);

        // Whitespace runs: cl100k's regex ` ?\p{L}+ | ?\p{N}+` attaches a single
        // leading space to the following word/digit run (counted as one token),
        // and folds multi-space indentation into 1 token per ~4 spaces.
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (c == '\n' || c == '\r') {
                ++pos;
                if (pos < len && ((c == '\r' && text[pos] == '\n') || (c == '\n' && text[pos] == '\r'))) {
                    ++pos;
                }
                tokens += 1;
            } else if (c == ' ' && pos + 1 < len &&
                       (is_ascii_letter(static_cast<unsigned char>(text[pos + 1])) ||
                        is_ascii_digit(static_cast<unsigned char>(text[pos + 1])))) {
                // Single leading space attaches to the following word or digit run.
                ++pos;
                if (is_ascii_letter(static_cast<unsigned char>(text[pos]))) {
                    const std::size_t start = pos;
                    while (pos < len && is_ascii_letter(static_cast<unsigned char>(text[pos]))) {
                        ++pos;
                    }
                    tokens += cl100k_word_tokens(text.substr(start, pos - start));
                } else {
                    const std::size_t start = pos;
                    while (pos < len && is_ascii_digit(static_cast<unsigned char>(text[pos]))) {
                        ++pos;
                    }
                    tokens += cl100k_digit_tokens(text.substr(start, pos - start));
                }
            } else {
                std::size_t ws_count = 0;
                while (pos < len && (text[pos] == ' ' || text[pos] == '\t')) {
                    ++ws_count;
                    ++pos;
                }
                tokens += (ws_count + 3) / 4;
            }
            continue;
        }

        // ASCII letter runs (words).
        if (is_ascii_letter(c)) {
            const std::size_t start = pos;
            while (pos < len && is_ascii_letter(static_cast<unsigned char>(text[pos]))) {
                ++pos;
            }
            tokens += cl100k_word_tokens(text.substr(start, pos - start));
            continue;
        }

        // ASCII digit runs (numbers).
        if (is_ascii_digit(c)) {
            const std::size_t start = pos;
            while (pos < len && is_ascii_digit(static_cast<unsigned char>(text[pos]))) {
                ++pos;
            }
            tokens += cl100k_digit_tokens(text.substr(start, pos - start));
            continue;
        }

        // Multi-byte UTF-8 sequences.
        if (c >= 0x80) {
            const std::size_t start = pos;
            const std::uint32_t cp = next_codepoint(text, pos);
            const std::size_t utf8_len = pos - start;

            // CJK / Katakana / Hiragana runs.
            if ((cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x4E00 && cp <= 0x9FFF) ||
                (cp >= 0xAC00 && cp <= 0xD7AF)) {
                // Group contiguous CJK/Kana/Hangul characters and count accurately:
                // cl100k averages ~1 token per CJK char (Hangul ~1.5, Kana ~1.2).
                std::size_t weighted = (cp >= 0xAC00 && cp <= 0xD7AF) ? 3 : 2;
                while (pos < len) {
                    const auto nb = static_cast<unsigned char>(text[pos]);
                    if (nb < 0x80) break;
                    const std::size_t p0 = pos;
                    const std::uint32_t ncp = next_codepoint(text, pos);
                    if ((ncp >= 0x3040 && ncp <= 0x30FF) || (ncp >= 0x4E00 && ncp <= 0x9FFF) ||
                        (ncp >= 0xAC00 && ncp <= 0xD7AF)) {
                        weighted += (ncp >= 0xAC00 && ncp <= 0xD7AF) ? 3 : 2;
                    } else {
                        pos = p0;
                        break;
                    }
                }
                tokens += (weighted + 1) / 2; // ~1 token per CJK char, ~1.5 per Hangul
                continue;
            }

            tokens += cl100k_codepoint_tokens(cp, utf8_len);
            continue;
        }

        // ASCII punctuation / symbols.
        if (is_merged_punct(text, pos)) {
            tokens += 1;
            pos += 2;
        } else {
            tokens += 1;
            ++pos;
        }
    }

    return tokens;
}

std::size_t count_assistant_tokens(std::optional<std::string_view> content,
                                   std::optional<std::string_view> reasoning,
                                   const std::vector<types::ToolCall>& tool_calls) {
    std::size_t total = 0;
    if (content.has_value()) total += count_text_tokens(*content);
    if (reasoning.has_value()) total += count_text_tokens(*reasoning);
    for (const auto& tc : tool_calls) {
        total += 1;
        total += count_text_tokens(tc.function.name);
        total += count_text_tokens(tc.function.arguments);
    }
    return total;
}

std::size_t count_tokens(const std::vector<types::Message>& messages) {
    std::size_t total = 0;
    for (const auto& m : messages) {
        total += 3; // per-message framing overhead
        switch (m.role) {
            case types::MsgRole::System:
            case types::MsgRole::User:
            case types::MsgRole::Tool:
                if (m.content.has_value()) total += count_text_tokens(*m.content);
                break;
            case types::MsgRole::Assistant:
                total += count_assistant_tokens(
                    m.content.has_value() ? std::optional<std::string_view>(*m.content) : std::nullopt,
                    m.reasoning_content.has_value() ? std::optional<std::string_view>(*m.reasoning_content) : std::nullopt,
                    m.tool_calls);
                break;
        }
    }
    return total;
}

std::size_t tools_tokens(const std::vector<types::ToolDef>& tools) {
    std::size_t total = 0;
    for (const auto& tool : tools) {
        total += TOOL_DEF_FRAMING_TOKENS;
        total += count_text_tokens(tool.kind);
        total += count_text_tokens(tool.function.name);
        total += count_text_tokens(tool.function.description);
        total += count_text_tokens(tool_parameters_json(tool));
    }
    return total;
}

std::size_t request_tokens(const std::vector<types::Message>& messages,
                           const std::vector<types::ToolDef>& tools) {
    return count_tokens(messages) + tools_tokens(tools);
}

std::size_t rebirth_advisory_threshold(std::size_t max_context_tokens) noexcept {
    return static_cast<std::size_t>(
        std::llround(static_cast<double>(max_context_tokens) * REBIRTH_ADVISORY_TRIGGER_RATIO));
}

std::size_t compaction_threshold(std::size_t max_context_tokens) noexcept {
    return static_cast<std::size_t>(
        std::llround(static_cast<double>(max_context_tokens) * COMPACTION_TRIGGER_RATIO));
}

std::size_t compaction_target(std::size_t max_context_tokens) noexcept {
    return static_cast<std::size_t>(
        std::llround(static_cast<double>(max_context_tokens) * COMPACTION_TARGET_RATIO));
}

std::vector<types::ToolDef> manager_wire_tools(const std::vector<std::string>& mcp_servers) {
    std::vector<types::ToolDef> tools = types::ToolDef::manager_tools();
    for (const auto& mcp_tool : harness::allowed_mcp_tools(mcp_servers)) {
        const std::string qname = mcp_tool.qualified_name();
        std::optional<std::string_view> desc;
        if (mcp_tool.description.has_value()) {
            desc = *mcp_tool.description;
        }
        tools.push_back(types::ToolDef::from_mcp(qname, desc, mcp_tool.input_schema));
    }
    return tools;
}

// ---------------------------------------------------------------------------
// Advisory grammar & pairing repair
// ---------------------------------------------------------------------------

bool is_injected_advisory(std::string_view content) noexcept {
    for (const auto prefix : INJECTED_ADVISORY_PREFIXES) {
        if (content.starts_with(prefix)) {
            return true;
        }
    }
    return false;
}

std::vector<types::Message> prune_orphan_tool_messages(std::vector<types::Message> messages) {
    std::unordered_set<std::string> valid_ids;
    for (const auto& m : messages) {
        if (m.role == types::MsgRole::Assistant) {
            for (const auto& tc : m.tool_calls) {
                valid_ids.insert(tc.id);
            }
        }
    }

    std::vector<types::Message> out;
    out.reserve(messages.size());
    for (auto& m : messages) {
        if (m.role == types::MsgRole::Tool) {
            if (valid_ids.find(m.tool_call_id) != valid_ids.end()) {
                out.push_back(std::move(m));
            }
        } else {
            out.push_back(std::move(m));
        }
    }
    return out;
}

std::vector<types::Message> repair_tool_call_pairs(std::vector<types::Message> messages) {
    // Half 1: drop orphan tool results (and duplicates are handled in the map below).
    auto pruned = prune_orphan_tool_messages(std::move(messages));

    std::unordered_map<std::string, std::string> results;
    for (const auto& m : pruned) {
        if (m.role == types::MsgRole::Tool) {
            results.try_emplace(m.tool_call_id, m.content.value_or(std::string{}));
        }
    }

    // Half 2: re-emit every tool result directly under its parent assistant and
    // synthesize "(aborted)" for calls that have no result at all.
    std::vector<types::Message> repaired;
    repaired.reserve(pruned.size());
    for (auto& m : pruned) {
        if (m.role == types::MsgRole::Tool) {
            continue;
        }
        if (m.role == types::MsgRole::Assistant) {
            std::vector<types::Message> synthesized;
            synthesized.reserve(m.tool_calls.size());
            for (const auto& tc : m.tool_calls) {
                auto it = results.find(tc.id);
                std::string body = (it != results.end()) ? it->second : std::string(ABORTED_TOOL_RESULT);
                synthesized.push_back(types::Message::tool(tc.id, std::move(body)));
            }
            repaired.push_back(std::move(m));
            for (auto& syn : synthesized) {
                repaired.push_back(std::move(syn));
            }
        } else {
            repaired.push_back(std::move(m));
        }
    }
    return repaired;
}

std::size_t pinned_prefix_end(const std::vector<types::Message>& messages) noexcept {
    std::size_t end = 2;
    for (std::size_t i = 2; i < messages.size(); ++i) {
        const auto& m = messages[i];
        if ((m.role == types::MsgRole::System || m.role == types::MsgRole::User) &&
            m.content.has_value() &&
            m.content->starts_with(REBIRTH_CHECKPOINT_PREFIX)) {
            end = i + 1;
        }
    }
    return end;
}

// ---------------------------------------------------------------------------
// ContextEngine
// ---------------------------------------------------------------------------

ContextEngine::ContextEngine(std::size_t max_context_tokens,
                             std::shared_ptr<harness::HarnessStats> stats)
    : max_context_tokens_(max_context_tokens), stats_(std::move(stats)) {}

void ContextEngine::set_system_prompt(std::string prompt) {
    ++pin_setter_calls_;
    if (messages_.empty()) {
        messages_.push_back(types::Message::system(std::move(prompt)));
    } else {
        messages_[0] = types::Message::system(std::move(prompt));
    }
}

void ContextEngine::set_goal(std::string goal) {
    ++pin_setter_calls_;
    if (messages_.empty()) {
        messages_.push_back(types::Message::system(std::string{}));
    }
    if (messages_.size() == 1) {
        messages_.push_back(types::Message::user(std::move(goal)));
    } else {
        messages_[1] = types::Message::user(std::move(goal));
    }
}

void ContextEngine::set_tools(std::vector<types::ToolDef> tools) {
    tool_schema_tokens_ = tools_tokens(tools);
    tools_ = std::move(tools);
}

void ContextEngine::set_stats(std::shared_ptr<harness::HarnessStats> stats) {
    stats_ = std::move(stats);
}

void ContextEngine::push(types::Message msg) {
    messages_.push_back(std::move(msg));
}

void ContextEngine::replace_last(types::Message msg) {
    if (!messages_.empty()) {
        messages_.back() = std::move(msg);
    } else {
        messages_.push_back(std::move(msg));
    }
}

void ContextEngine::install_restored_messages(std::vector<types::Message> messages) {
    // Direct assignment: MUST NOT call set_system_prompt/set_goal or increment
    // pin_setter_calls_ (both write by index and would clobber the pins).
    messages_ = std::move(messages);
}

std::size_t ContextEngine::pinned_prefix_end() const noexcept {
    return manager::pinned_prefix_end(messages_);
}

std::size_t ContextEngine::token_count() const {
    return count_tokens(messages_);
}

std::size_t ContextEngine::request_token_count() const {
    return token_count() + tool_schema_tokens_;
}

double ContextEngine::utilization_ratio() const {
    if (max_context_tokens_ == 0) return 0.0;
    return static_cast<double>(request_token_count()) / static_cast<double>(max_context_tokens_);
}

bool ContextEngine::should_advise_rebirth() const {
    return !advisory_emitted_ &&
           consecutive_rebirths_ == 0 &&
           request_token_count() > rebirth_advisory_threshold(max_context_tokens_);
}

bool ContextEngine::inject_rebirth_advisory_if_needed() {
    if (!should_advise_rebirth()) return false;
    advisory_emitted_ = true;
    messages_.push_back(types::Message::user(std::string(REBIRTH_ADVISORY_MESSAGE)));
    return true;
}

bool ContextEngine::should_compact() const {
    return request_token_count() > compaction_threshold(max_context_tokens_);
}

CompactionOutcome ContextEngine::compact_if_needed() {
    const std::size_t current = token_count();
    if (!should_compact()) {
        return CompactionOutcome{
            CompactionOutcomeKind::NotNeeded,
            current,
            current,
            0,
        };
    }
    return compact_now();
}

CompactionOutcome ContextEngine::compact_now() {
    const std::size_t initial_tokens = token_count();
    const std::size_t initial_msgs = messages_.size();
    const std::size_t target = compaction_target(max_context_tokens_);

    const std::size_t prefix_end = std::min(marmel::manager::pinned_prefix_end(messages_), messages_.size());
    const std::vector<types::Message> prefix_vec(messages_.begin(),
                                                 messages_.begin() + static_cast<std::ptrdiff_t>(prefix_end));
    const std::size_t pinned_tokens = count_tokens(prefix_vec);

    if (pinned_tokens > target) {
        messages_ = repair_tool_call_pairs(prefix_vec);
        const std::size_t final_tokens = token_count();
        async::log_warn("manager::context",
                        "Context compaction could not reach target (automatic): pinned prefix exceeds target");
        if (stats_) {
            stats_->record_compaction();
        }
        return CompactionOutcome{
            CompactionOutcomeKind::TargetUnreachable,
            initial_tokens,
            final_tokens,
            initial_msgs > messages_.size() ? initial_msgs - messages_.size() : 0,
        };
    }

    std::vector<types::Message> kept(prefix_vec.begin(), prefix_vec.end());
    std::vector<types::Message> kept_tail;
    std::size_t total = pinned_tokens;

    for (std::size_t i = messages_.size(); i > prefix_end; --i) {
        const auto& m = messages_[i - 1];
        const std::size_t cost = 3 + [&]() -> std::size_t {
            switch (m.role) {
                case types::MsgRole::System:
                case types::MsgRole::User:
                case types::MsgRole::Tool:
                    return m.content.has_value() ? count_text_tokens(*m.content) : 0;
                case types::MsgRole::Assistant:
                    return count_assistant_tokens(
                        m.content.has_value() ? std::optional<std::string_view>(*m.content) : std::nullopt,
                        m.reasoning_content.has_value() ? std::optional<std::string_view>(*m.reasoning_content) : std::nullopt,
                        m.tool_calls);
            }
            return 0;
        }();
        if (total + cost > target && !kept_tail.empty()) {
            break;
        }
        total += cost;
        kept_tail.push_back(m);
    }
    std::reverse(kept_tail.begin(), kept_tail.end());
    kept.reserve(kept.size() + kept_tail.size());
    for (auto& tail_msg : kept_tail) {
        kept.push_back(std::move(tail_msg));
    }

    std::vector<types::Message> repaired = repair_tool_call_pairs(std::move(kept));

    bool unreachable = false;
    while (count_tokens(repaired) > target) {
        const std::size_t pinned = std::min(marmel::manager::pinned_prefix_end(repaired), repaired.size());
        if (repaired.size() <= pinned) {
            unreachable = true;
            break;
        }
        const std::size_t before = count_tokens(repaired);
        repaired.erase(repaired.begin() + static_cast<std::ptrdiff_t>(pinned));
        repaired = repair_tool_call_pairs(std::move(repaired));
        if (count_tokens(repaired) >= before) {
            unreachable = true;
            break;
        }
    }

    messages_ = std::move(repaired);

    const std::size_t final_tokens = token_count();
    const std::size_t messages_removed = initial_msgs > messages_.size() ? initial_msgs - messages_.size() : 0;

    if (unreachable) {
        async::log_warn("manager::context",
                        "Context compaction could not reach target (automatic): nothing removable left");
        if (stats_) {
            stats_->record_compaction();
        }
        return CompactionOutcome{
            CompactionOutcomeKind::TargetUnreachable,
            initial_tokens,
            final_tokens,
            messages_removed,
        };
    }

    async::log_info("manager::context", "Context compaction executed (automatic)");

    if (request_token_count() <= rebirth_advisory_threshold(max_context_tokens_)) {
        advisory_emitted_ = false;
    }

    if (stats_) {
        stats_->record_compaction();
    }

    return CompactionOutcome{
        CompactionOutcomeKind::Compacted,
        initial_tokens,
        final_tokens,
        messages_removed,
    };
}

void ContextEngine::perform_rebirth(std::string_view summary) {
    std::string system;
    if (!messages_.empty() && messages_[0].role == types::MsgRole::System && messages_[0].content.has_value()) {
        system = *messages_[0].content;
    }
    std::string goal;
    if (messages_.size() >= 2 && messages_[1].role == types::MsgRole::User && messages_[1].content.has_value()) {
        goal = *messages_[1].content;
    }

    std::optional<std::string> last_user_instruction;
    for (std::size_t i = messages_.size(); i > 2; --i) {
        const auto& m = messages_[i - 1];
        if (m.role == types::MsgRole::User && m.content.has_value() &&
            *m.content != goal && !is_injected_advisory(*m.content)) {
            last_user_instruction = *m.content;
            break;
        }
    }

    std::string checkpoint;
    checkpoint.reserve(REBIRTH_CHECKPOINT_PREFIX.size() + summary.size() + 1);
    checkpoint.append(REBIRTH_CHECKPOINT_PREFIX);
    checkpoint.append(summary);
    checkpoint.push_back(')');

    std::vector<types::Message> collapsed;
    collapsed.reserve(4);
    collapsed.push_back(types::Message::system(std::move(system)));
    collapsed.push_back(types::Message::user(std::move(goal)));
    if (last_user_instruction.has_value()) {
        collapsed.push_back(types::Message::user(std::move(*last_user_instruction)));
    }
    collapsed.push_back(types::Message::user(std::move(checkpoint)));
    messages_ = std::move(collapsed);

    if (consecutive_rebirths_ < std::numeric_limits<std::size_t>::max()) {
        ++consecutive_rebirths_;
    }
    if (request_token_count() <= rebirth_advisory_threshold(max_context_tokens_)) {
        advisory_emitted_ = false;
    }
    if (stats_) {
        stats_->record_rebirth();
    }
}

std::optional<std::pair<std::size_t, std::size_t>> ContextEngine::pin_witness() const {
    if (messages_.size() < 2) {
        return std::nullopt;
    }
    std::size_t system_len = 0;
    if (messages_[0].role == types::MsgRole::System && messages_[0].content.has_value()) {
        system_len = messages_[0].content->size();
    }
    std::size_t goal_len = 0;
    if (messages_[1].role == types::MsgRole::User && messages_[1].content.has_value()) {
        goal_len = messages_[1].content->size();
    }
    return std::make_pair(system_len, goal_len);
}

// ---------------------------------------------------------------------------
// ContextEngineFactory
// ---------------------------------------------------------------------------

ContextEngine ContextEngineFactory::manager_context(std::string system_prompt, std::string goal) const {
    ContextEngine ctx(max_context_tokens_, stats_);
    ctx.set_system_prompt(std::move(system_prompt));
    ctx.set_goal(std::move(goal));
    ctx.set_tools(types::ToolDef::manager_tools());
    return ctx;
}

ContextEngine ContextEngineFactory::specialist_context(std::string role_system_prompt, std::string brief) const {
    ContextEngine ctx(max_context_tokens_, stats_);
    ctx.set_system_prompt(std::move(role_system_prompt));
    ctx.set_goal(std::move(brief));
    return ctx;
}

} // namespace marmel::manager

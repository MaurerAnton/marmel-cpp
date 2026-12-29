// SPDX-License-Identifier: AGPL-3.0-only
// Resilience loop monitor: XML tool rescue (fence-aware), semantic tool
// repetition & alternating cycle detector, rolling 16384-char text-repetition
// breaker with code-pattern exemptions, and orphan tool-message pruning.
// Rust origin: src/harness/monitor/{mod,common,code,repetition,xml}.rs.

#include "marmel/harness/monitor.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"

namespace marmel::harness::monitor {

namespace {

constexpr std::size_t TAIL_SCAN_WINDOW = 4096;
constexpr std::size_t LINE_WINDOW = 256;
constexpr std::size_t WORD_WINDOW = 512;

bool contains_sv(std::string_view hay, std::string_view needle) noexcept {
    return hay.find(needle) != std::string_view::npos;
}

bool is_alnum_ascii_or_utf8(char c) noexcept {
    unsigned char uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || uc >= 0x80;
}

bool has_alphanumeric(std::string_view s) noexcept {
    for (char c : s) {
        if (is_alnum_ascii_or_utf8(c)) return true;
    }
    return false;
}

bool is_code_pattern(std::string_view s) {
    std::string_view t = text_util::trim(s);
    if (t.empty()) return false;
    for (char c : t) {
        if (c == ',' || c == ';' || c == '(' || c == ')' || c == '[' || c == ']' ||
            c == '{' || c == '}' || c == '=') {
            return true;
        }
    }
    if (contains_sv(t, "->") || contains_sv(t, "::") || contains_sv(t, "=>") ||
        contains_sv(t, "0x")) {
        return true;
    }
    static constexpr std::array<std::string_view, 9> kPrims = {
        "true", "false", "null", "None", "Some", "Ok", "Err", "nil", "undefined",
    };
    for (auto p : kPrims) {
        if (t == p) return true;
    }
    bool all_num = true;
    for (unsigned char c : t) {
        if (!std::isdigit(c) && c != '.' && c != '_') {
            all_num = false;
            break;
        }
    }
    return all_num;
}

bool is_code_line(std::string_view s) {
    std::string_view t = text_util::trim(s);
    if (t.empty()) return false;

    if (t.substr(0, 3) == "```" || t.substr(0, 3) == "~~~") return true;
    if (t.substr(0, 2) == "//" || t.substr(0, 2) == "/*" ||
        t.front() == '*' || t.front() == '#' || t.front() == '@') {
        return true;
    }
    char last = t.back();
    if (last == ';' || last == '{' || last == '}' || last == ',' ||
        last == ')' || last == ']' || last == ':' || last == '\\') {
        return true;
    }
    static constexpr std::array<std::string_view, 18> kOps = {
        "::", "->", "=>", "==", "!=", "<=", ">=", "+=", "-=", "*=",
        "&&", "||", "()", "[]", "{}", "println!", "assert!", "assert_eq!",
    };
    for (auto op : kOps) {
        if (contains_sv(t, op)) return true;
    }

    std::size_t word_end = 0;
    while (word_end < t.size() &&
           (std::isalnum(static_cast<unsigned char>(t[word_end])) || t[word_end] == '_')) {
        ++word_end;
    }
    std::string_view first_word = t.substr(0, word_end);
    static constexpr std::array<std::string_view, 51> kKeywords = {
        "fn", "pub", "let", "mut", "const", "static", "struct", "enum", "impl", "trait",
        "type", "use", "mod", "return", "if", "else", "match", "for", "while", "loop",
        "break", "continue", "def", "class", "import", "from", "var", "val", "function",
        "export", "public", "private", "protected", "case", "default", "switch", "try",
        "catch", "finally", "throw", "async", "await", "package", "include", "SELECT",
        "INSERT", "UPDATE", "DELETE", "WHERE", "FROM", "CREATE",
    };
    for (auto kw : kKeywords) {
        if (first_word == kw) return true;
    }
    return false;
}

bool is_code_word(std::string_view w) {
    std::string lower = text_util::to_ascii_lower(w);
    static constexpr std::array<std::string_view, 74> kCodeWords = {
        "fn", "pub", "let", "mut", "const", "static", "struct", "enum", "impl", "trait",
        "type", "use", "mod", "return", "if", "else", "match", "for", "while", "loop",
        "break", "continue", "def", "class", "import", "from", "var", "val", "function",
        "export", "public", "private", "protected", "case", "default", "switch", "try",
        "catch", "finally", "throw", "async", "await", "self", "super", "crate", "true",
        "false", "none", "some", "ok", "err", "nil", "null", "int", "i32", "i64", "u32",
        "u64", "usize", "isize", "str", "string", "vec", "bool", "void", "char", "float",
        "double", "assert", "asserteq", "println", "printf", "stdout", "stderr",
    };
    for (auto kw : kCodeWords) {
        if (lower == kw) return true;
    }
    return false;
}

bool is_markdown_divider(std::string_view s) {
    std::string_view t = text_util::trim(s);
    if (t.empty()) return false;
    for (char c : t) {
        if (c != '-' && c != '=' && c != '*' && c != '`' && c != '#' && c != '_') {
            return false;
        }
    }
    return true;
}

// ── Semantic JSON equality (pagination keys stripped recursively) ────────────

Json strip_pagination(const Json& value) {
    if (value.is_object()) {
        Json::Object out;
        for (const auto& [k, v] : value.as_object()) {
            if (k == "offset" || k == "page") continue;
            out.emplace(k, strip_pagination(v));
        }
        return Json(std::move(out));
    }
    if (value.is_array()) {
        Json::Array out;
        out.reserve(value.as_array().size());
        for (const auto& item : value.as_array()) {
            out.push_back(strip_pagination(item));
        }
        return Json(std::move(out));
    }
    return value;
}

bool is_pagination_tool(std::string_view name) noexcept {
    return name == tool_names::TOOL_READ_FILE || name == tool_names::TOOL_GREP_SEARCH;
}

bool pagination_only_differs(const Json& a, const Json& b) {
    return a != b && semantic_json_eq(a, b);
}

bool record_semantically_eq(const ToolCallRecord& a, const ToolCallRecord& b) {
    return a.name == b.name && semantic_json_eq(a.arguments, b.arguments);
}

bool is_consecutive_repeat(const ToolCallRecord& prev, const ToolCallRecord& cur) {
    if (prev.name != cur.name) return false;
    if (is_pagination_tool(prev.name) && pagination_only_differs(prev.arguments, cur.arguments)) {
        return false;
    }
    return prev.arguments == cur.arguments;
}

// ── Fence detection & XML tool rescue helpers ────────────────────────────────

std::optional<std::pair<char, std::size_t>> fence_delimiter(std::string_view line) {
    std::string_view trimmed = text_util::trim_start(line);
    if (trimmed.empty()) return std::nullopt;
    char first = trimmed.front();
    if (first != '`' && first != '~') return std::nullopt;
    std::size_t run = 0;
    while (run < trimmed.size() && trimmed[run] == first) {
        ++run;
    }
    if (run < 3) return std::nullopt;
    return std::pair<char, std::size_t>{first, run};
}

std::optional<std::pair<std::size_t, std::size_t>> find_next_tool_call_block(std::string_view text,
                                                                             std::size_t from) {
    if (from >= text.size()) return std::nullopt;
    std::string_view rest = text.substr(from);

    if (std::size_t rel = rest.find("<tool_call"); rel != std::string_view::npos) {
        std::size_t start = from + rel;
        std::string_view sub = rest.substr(rel);
        if (std::size_t close_rel = sub.find("</tool_call>"); close_rel != std::string_view::npos) {
            std::size_t end = start + close_rel + std::string_view("</tool_call>").size();
            return std::pair<std::size_t, std::size_t>{start, end};
        }
    }

    std::size_t search = from;
    while (search < text.size()) {
        std::size_t rel = text.substr(search).find("tool_call");
        if (rel == std::string_view::npos) return std::nullopt;
        std::size_t candidate = search + rel;
        std::size_t after = candidate + std::string_view("tool_call").size();
        std::size_t pos = after;
        while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
            ++pos;
        }
        if (text.substr(pos).substr(0, 10) == "<function=") {
            std::size_t fc_rel = text.substr(pos).find("</function>");
            if (fc_rel != std::string_view::npos) {
                std::size_t end = pos + fc_rel + std::string_view("</function>").size();
                return std::pair<std::size_t, std::size_t>{candidate, end};
            }
            return std::nullopt;
        }
        search = after;
    }
    return std::nullopt;
}

std::string_view extract_inner_text(std::string_view block) {
    std::size_t open_end = block.find('>');
    if (open_end == std::string_view::npos) return block;
    std::size_t start = open_end + 1;
    std::size_t close = block.find("</tool_call>", start);
    if (close != std::string_view::npos) {
        return block.substr(start, close - start);
    }
    return block.substr(start);
}

std::optional<std::string> extract_attribute(std::string_view block, std::string_view attr) {
    // Only inspect attributes on the opening tag (e.g. `<tool_call function="read_file">`),
    // never inside nested `<function=...><parameter=...>` body elements.
    std::size_t open_end = block.find('>');
    std::string_view open_tag = (open_end == std::string_view::npos) ? block : block.substr(0, open_end);
    std::string needle = std::string(attr) + "=";
    std::size_t idx = open_tag.find(needle);
    if (idx == std::string_view::npos) return std::nullopt;
    std::string_view after = text_util::trim_start(open_tag.substr(idx + needle.size()));
    if (after.empty()) return std::nullopt;
    if (after.front() == '"') {
        after.remove_prefix(1);
        std::size_t end = after.find('"');
        if (end == std::string_view::npos) return std::nullopt;
        return std::string(after.substr(0, end));
    }
    std::size_t end = 0;
    while (end < after.size() && after[end] != '>' &&
           !std::isspace(static_cast<unsigned char>(after[end]))) {
        ++end;
    }
    if (end == 0) return std::nullopt;
    return std::string(after.substr(0, end));
}

Json canonicalize_arguments(std::string_view name, Json arguments) {
    if (name != tool_names::TOOL_GREP_SEARCH || !arguments.is_object()) {
        return arguments;
    }
    auto& obj = arguments.as_object();
    auto q_it = obj.find("query");
    if (q_it != obj.end()) {
        Json val = std::move(q_it->second);
        obj.erase(q_it);
        if (obj.find("pattern") == obj.end()) {
            obj.emplace("pattern", std::move(val));
        }
    }
    return arguments;
}

types::ToolCall make_rescued_call(std::string name, Json arguments) {
    Json canon = canonicalize_arguments(name, std::move(arguments));
    std::string args_str = canon.is_string() ? canon.as_string() : canon.dump();
    return types::ToolCall::make("call_text_" + async::generate_uuid_v4(), std::move(name),
                                 std::move(args_str));
}

std::optional<std::pair<std::string, Json>> try_embedded_json(std::string_view block) {
    std::string_view inner = text_util::trim(extract_inner_text(block));
    auto parsed = Json::try_parse(inner);
    if (!parsed.has_value() || !parsed->is_object()) return std::nullopt;

    const Json* fn = parsed->get("function");
    if (!fn || !fn->is_string()) fn = parsed->get("name");
    if (!fn || !fn->is_string()) return std::nullopt;

    Json args = parsed->contains("arguments") ? (*parsed)["arguments"] : Json(nullptr);
    return std::pair<std::string, Json>{fn->as_string(), std::move(args)};
}

std::optional<types::ToolCall> try_legacy_function_block(std::string_view block) {
    constexpr std::string_view kFuncOpen = "<function=";
    std::size_t func_start = block.find(kFuncOpen);
    if (func_start == std::string_view::npos) return std::nullopt;
    std::size_t name_start = func_start + kFuncOpen.size();
    std::size_t name_end_rel = block.substr(name_start).find('>');
    if (name_end_rel == std::string_view::npos) return std::nullopt;
    std::size_t name_end = name_start + name_end_rel;
    std::string name(text_util::trim(block.substr(name_start, name_end - name_start)));

    std::size_t body_start = name_end + 1;
    std::size_t body_end_rel = block.substr(body_start).find("</function>");
    if (body_end_rel == std::string_view::npos) return std::nullopt;
    std::string_view body = block.substr(body_start, body_end_rel);

    Json::Object map;
    std::size_t cursor = 0;
    constexpr std::string_view kParamOpen = "<parameter=";
    constexpr std::string_view kParamClose = "</parameter>";
    while (cursor < body.size()) {
        std::size_t rel = body.substr(cursor).find(kParamOpen);
        if (rel == std::string_view::npos) break;
        std::size_t p_start = cursor + rel;
        std::size_t key_start = p_start + kParamOpen.size();
        std::size_t key_end_rel = body.substr(key_start).find('>');
        if (key_end_rel == std::string_view::npos) return std::nullopt;
        std::string key(text_util::trim(body.substr(key_start, key_end_rel)));
        std::size_t val_start = key_start + key_end_rel + 1;
        std::size_t val_end_rel = body.substr(val_start).find(kParamClose);
        if (val_end_rel != std::string_view::npos) {
            std::string val(text_util::trim(body.substr(val_start, val_end_rel)));
            map[key] = Json(std::move(val));
            cursor = val_start + val_end_rel + kParamClose.size();
        } else {
            cursor = val_start;
        }
    }

    Json args = map.empty() ? Json(std::string(text_util::trim(body))) : Json(std::move(map));
    return make_rescued_call(std::move(name), std::move(args));
}

std::optional<types::ToolCall> parse_tool_call_block(std::string_view block) {
    if (auto emb = try_embedded_json(block); emb.has_value()) {
        return make_rescued_call(std::move(emb->first), std::move(emb->second));
    }

    auto fn_attr = extract_attribute(block, "function");
    if (!fn_attr.has_value()) {
        fn_attr = extract_attribute(block, "name");
    }
    if (fn_attr.has_value()) {
        std::string name = std::move(*fn_attr);
        std::string_view inner = text_util::trim(extract_inner_text(block));
        Json::Object map;
        if (auto parsed = Json::try_parse(inner); parsed.has_value() && parsed->is_object()) {
            map = parsed->as_object();
        } else if (!inner.empty()) {
            if (name == tool_names::TOOL_WRITE_FILE || name == tool_names::TOOL_REPLACE) {
                map["content"] = Json(std::string(inner));
            } else if (name == tool_names::TOOL_READ_FILE) {
                map["path"] = Json(std::string(inner));
            } else if (name == tool_names::TOOL_RUN_COMMAND) {
                map["command"] = Json(std::string(inner));
            } else if (name == tool_names::TOOL_GREP_SEARCH || name == tool_names::TOOL_GLOB) {
                map["pattern"] = Json(std::string(inner));
            }
        }

        static constexpr std::array<std::string_view, 12> kAttrs = {
            "path", "file", "file_path", "filepath", "filename", "command",
            "query", "pattern", "doc", "destination", "dest", "target",
        };
        for (auto attr : kAttrs) {
            if (auto val = extract_attribute(block, attr); val.has_value()) {
                if (map.find(std::string(attr)) == map.end()) {
                    map.emplace(std::string(attr), Json(std::move(*val)));
                }
            }
        }

        Json args = map.empty() ? Json(std::string(inner)) : Json(std::move(map));
        return make_rescued_call(std::move(name), std::move(args));
    }

    return try_legacy_function_block(block);
}

// ── UTF-8 helper for text repetition detector ────────────────────────────────

std::vector<std::uint32_t> decode_utf8_codepoints(std::string_view s) {
    std::vector<std::uint32_t> out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 < 0x80) {
            out.push_back(b0);
            ++i;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < s.size()) {
            out.push_back(((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu));
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < s.size()) {
            out.push_back(((b0 & 0x0Fu) << 12) |
                          ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[i + 2]) & 0x3Fu));
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < s.size()) {
            out.push_back(((b0 & 0x07u) << 18) |
                          ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                          ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[i + 3]) & 0x3Fu));
            i += 4;
        } else {
            out.push_back(b0);
            ++i;
        }
    }
    return out;
}

std::string encode_utf8_slice(const std::vector<std::uint32_t>& cps,
                              std::size_t start,
                              std::size_t count) {
    std::string out;
    out.reserve(count);
    for (std::size_t k = 0; k < count && start + k < cps.size(); ++k) {
        std::uint32_t cp = cps[start + k];
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

std::string strip_word_punct(std::string_view raw) {
    std::size_t s = 0;
    std::size_t e = raw.size();
    while (s < e && !is_alnum_ascii_or_utf8(raw[s])) ++s;
    while (e > s && !is_alnum_ascii_or_utf8(raw[e - 1])) --e;
    return std::string(raw.substr(s, e - s));
}

} // namespace

bool semantic_json_eq(const Json& a, const Json& b) {
    return strip_pagination(a) == strip_pagination(b);
}

std::vector<CodeSpan> find_fenced_code_spans(std::string_view text) {
    std::vector<CodeSpan> spans;
    bool inside = false;
    char fence_ch = 0;
    std::size_t fence_len = 0;
    std::size_t open_start = 0;

    std::size_t offset = 0;
    while (offset < text.size()) {
        std::size_t nl = text.find('\n', offset);
        std::size_t line_end = (nl == std::string_view::npos) ? text.size() : (nl + 1);
        std::string_view line = text.substr(offset, line_end - offset);

        auto delim = fence_delimiter(line);
        if (!inside) {
            if (delim.has_value()) {
                inside = true;
                fence_ch = delim->first;
                fence_len = delim->second;
                open_start = offset;
            }
        } else if (delim.has_value() && delim->first == fence_ch && delim->second >= fence_len) {
            inside = false;
            spans.push_back(CodeSpan{open_start, line_end});
        }
        offset = line_end;
    }
    if (inside) {
        spans.push_back(CodeSpan{open_start, text.size()});
    }
    return spans;
}

bool index_inside_code_fence(std::size_t idx, const std::vector<CodeSpan>& spans) {
    for (const auto& sp : spans) {
        if (idx >= sp.start && idx < sp.end) return true;
    }
    return false;
}

std::vector<types::ToolCall> XMLToolRescue::rescue(std::string_view text) const {
    std::vector<types::ToolCall> calls;
    const auto fenced = find_fenced_code_spans(text);
    std::size_t scan_from = 0;

    while (auto blk = find_next_tool_call_block(text, scan_from)) {
        const auto [start, end] = *blk;
        if (!index_inside_code_fence(start, fenced)) {
            if (auto call = parse_tool_call_block(text.substr(start, end - start)); call.has_value()) {
                calls.push_back(std::move(*call));
            }
        }
        scan_from = end;
    }

    if (!calls.empty() && stats_) {
        stats_->record_xml_rescue();
    }
    return calls;
}

ToolRepetitionDetector::ToolRepetitionDetector(std::size_t threshold)
    : threshold_(std::max<std::size_t>(threshold, 2)) {}

Intervention ToolRepetitionDetector::evaluate(ToolCallRecord record) {
    Intervention result = Intervention::None;

    // 1. Consecutive rebirth calls are always blocked immediately.
    if (record.name == tool_names::TOOL_REBIRTH && !buffer_.empty() &&
        buffer_.back().name == tool_names::TOOL_REBIRTH) {
        result = Intervention::Block;
    } else {
        // 2. Consecutive identical repetition (>= threshold, pagination exempt)
        std::size_t consec = 1;
        for (auto it = buffer_.rbegin(); it != buffer_.rend(); ++it) {
            if (is_consecutive_repeat(*it, record)) {
                ++consec;
                if (consec >= threshold_) {
                    result = Intervention::Block;
                    break;
                }
            } else {
                break;
            }
        }

        // 3. Alternating 2-call cycle repeated >= threshold full cycles
        if (result == Intervention::None) {
            std::vector<const ToolCallRecord*> all;
            all.reserve(buffer_.size() + 1);
            for (const auto& rec : buffer_) all.push_back(&rec);
            all.push_back(&record);

            const std::size_t n = all.size();
            const std::size_t needed = threshold_ * 2;
            if (n >= needed) {
                const ToolCallRecord* a = all[n - 1];
                const ToolCallRecord* b = all[n - 2];
                if (!record_semantically_eq(*a, *b)) {
                    std::size_t matched_dist = n;
                    for (std::size_t i = n - 1; i > 0; --i) {
                        const std::size_t idx = i - 1;
                        const std::size_t dist = n - 1 - idx;
                        const ToolCallRecord* expected = (dist % 2 == 0) ? a : b;
                        if (!record_semantically_eq(*all[idx], *expected)) {
                            matched_dist = dist;
                            break;
                        }
                    }
                    if (matched_dist / 2 >= threshold_) {
                        result = Intervention::Cut;
                    }
                }
            }
        }
    }

    if (buffer_.size() == MAX_HISTORY) {
        buffer_.pop_front();
    }
    buffer_.push_back(std::move(record));
    return result;
}

RepetitionDetector::RepetitionDetector(std::size_t threshold, std::size_t min_len)
    : threshold_(std::max<std::size_t>(threshold, 2)),
      min_len_(std::max<std::size_t>(min_len, 1)) {}

void RepetitionDetector::push(std::string_view chunk) {
    if (chunk.empty()) return;
    buffer_.append(chunk);
    // Keep at most BUFFER_CAP_CHARS UTF-8 characters (bounded on a valid char boundary).
    const std::size_t char_cnt = text_util::utf8_char_count(buffer_);
    if (char_cnt > BUFFER_CAP_CHARS) {
        const std::size_t drop_chars = char_cnt - BUFFER_CAP_CHARS;
        std::size_t byte_pos = 0;
        std::size_t dropped = 0;
        while (byte_pos < buffer_.size() && dropped < drop_chars) {
            unsigned char b = static_cast<unsigned char>(buffer_[byte_pos]);
            std::size_t step = 1;
            if (b < 0x80) step = 1;
            else if ((b & 0xE0) == 0xC0) step = 2;
            else if ((b & 0xF0) == 0xE0) step = 3;
            else if ((b & 0xF8) == 0xF0) step = 4;
            byte_pos = std::min(buffer_.size(), byte_pos + step);
            ++dropped;
        }
        buffer_.erase(0, byte_pos);
    }
}

bool RepetitionDetector::is_repeating() const {
    if (buffer_.empty()) return false;

    // 1. Bounded tail-period scan over last TAIL_SCAN_WINDOW codepoints.
    const auto cps = decode_utf8_codepoints(buffer_);
    const std::size_t n = cps.size();
    const std::size_t scan_chars = std::min(n, TAIL_SCAN_WINDOW);
    const std::size_t max_pat = scan_chars / threshold_;

    for (std::size_t pat_len = max_pat; pat_len >= min_len_; --pat_len) {
        if (n < pat_len * threshold_) {
            if (pat_len == min_len_) break;
            continue;
        }
        const std::uint32_t tail_cp = cps[n - 1];
        bool ok = true;
        for (std::size_t g = 1; g < threshold_; ++g) {
            if (cps[n - g * pat_len - 1] != tail_cp) {
                ok = false;
                break;
            }
        }
        if (ok) {
            for (std::size_t off = 0; off < pat_len && ok; ++off) {
                const std::uint32_t cp = cps[n - pat_len + off];
                for (std::size_t g = 1; g < threshold_; ++g) {
                    if (cps[n - pat_len + off - g * pat_len] != cp) {
                        ok = false;
                        break;
                    }
                }
            }
        }
        if (ok) {
            std::string pat_str = encode_utf8_slice(cps, n - pat_len, pat_len);
            if (has_alphanumeric(pat_str) && !(pat_len < 16 && is_code_pattern(pat_str))) {
                return true;
            }
        }
        if (pat_len == min_len_) break;
    }

    // 2. Bounded line & bigram & conversational line repetition rules.
    struct LineEntry {
        std::string text;
        bool is_code = false;
        bool divider = false;
        bool alnum = false;
    };
    std::vector<LineEntry> lines;
    {
        std::size_t pos = 0;
        while (pos <= buffer_.size()) {
            std::size_t nl = buffer_.find('\n', pos);
            std::string_view raw = (nl == std::string_view::npos)
                                       ? std::string_view(buffer_).substr(pos)
                                       : std::string_view(buffer_).substr(pos, nl - pos);
            std::string_view t = text_util::trim(raw);
            if (!t.empty()) {
                lines.push_back(LineEntry{std::string(t), is_code_line(t),
                                          is_markdown_divider(t), has_alphanumeric(t)});
            }
            if (nl == std::string_view::npos) break;
            pos = nl + 1;
        }
    }
    if (lines.size() > LINE_WINDOW) {
        lines.erase(lines.begin(),
                    lines.begin() + static_cast<std::ptrdiff_t>(lines.size() - LINE_WINDOW));
    }

    const std::size_t th = std::max<std::size_t>(threshold_, 3);
    const std::size_t ln = lines.size();
    if (ln >= th) {
        // 2a. Consecutive identical line repeats at the tail
        const auto& last = lines.back();
        if (last.text.size() >= 8 && last.alnum && !last.divider) {
            std::size_t consec = 1;
            const std::size_t limit = last.is_code ? (th * 3) : th;
            for (std::size_t i = 2; i <= ln && consec < limit; ++i) {
                if (lines[ln - i].text == last.text) {
                    ++consec;
                } else {
                    break;
                }
            }
            if (consec >= limit) return true;
        }

        // 2b. 2-line sequence (bigram) repeated >= th times
        std::map<std::pair<std::string_view, std::string_view>, std::size_t> bigrams;
        for (std::size_t i = 0; i + 1 < ln; ++i) {
            const auto& a = lines[i];
            const auto& b = lines[i + 1];
            if (a.is_code || b.is_code) continue;
            if (a.text.size() >= 6 && b.text.size() >= 6 && (a.alnum || b.alnum) &&
                !a.divider && !b.divider) {
                std::size_t& cnt = bigrams[{a.text, b.text}];
                if (++cnt >= th) return true;
            }
        }

        // 2c. Non-trivial conversational line appearing >= th * 2 times
        std::unordered_map<std::string_view, std::size_t> line_counts;
        for (const auto& entry : lines) {
            if (entry.is_code) continue;
            if (entry.text.size() >= 25 && entry.alnum && !entry.divider) {
                if (++line_counts[entry.text] >= th * 2) return true;
            }
        }
    }

    // 3. Word 4-gram sequence repeated >= th times in bounded rolling word window.
    struct WordEntry {
        std::string text;
        bool is_code = false;
    };
    std::vector<WordEntry> words;
    {
        std::size_t i = 0;
        while (i < buffer_.size()) {
            while (i < buffer_.size() && std::isspace(static_cast<unsigned char>(buffer_[i]))) ++i;
            std::size_t start = i;
            while (i < buffer_.size() && !std::isspace(static_cast<unsigned char>(buffer_[i]))) ++i;
            if (i > start) {
                std::string w = strip_word_punct(std::string_view(buffer_).substr(start, i - start));
                if (!w.empty()) {
                    bool cw = is_code_word(w);
                    words.push_back(WordEntry{std::move(w), cw});
                }
            }
        }
    }
    if (words.size() > WORD_WINDOW) {
        words.erase(words.begin(),
                    words.begin() + static_cast<std::ptrdiff_t>(words.size() - WORD_WINDOW));
    }
    if (words.size() >= 4) {
        std::map<std::array<std::string_view, 4>, std::size_t> ngrams;
        for (std::size_t i = 0; i + 3 < words.size(); ++i) {
            if (words[i].is_code || words[i + 1].is_code || words[i + 2].is_code ||
                words[i + 3].is_code) {
                continue;
            }
            const std::size_t total_len = words[i].text.size() + words[i + 1].text.size() +
                                          words[i + 2].text.size() + words[i + 3].text.size();
            if (total_len >= 12) {
                std::array<std::string_view, 4> key = {
                    words[i].text, words[i + 1].text, words[i + 2].text, words[i + 3].text};
                if (++ngrams[key] >= th) return true;
            }
        }
    }

    return false;
}

void RepetitionDetector::clear() {
    buffer_.clear();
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
            if (valid_ids.count(m.tool_call_id) == 0) {
                continue;
            }
        }
        out.push_back(std::move(m));
    }
    return out;
}

HarnessMonitor::HarnessMonitor(std::shared_ptr<HarnessStats> stats,
                               const config::MonitoringConfig& monitoring)
    : xml_(stats),
      tool_rep_(monitoring.repetition_threshold),
      text_rep_(monitoring.repetition_threshold, monitoring.min_pattern_len),
      stats_(std::move(stats)),
      repetition_fired_(false) {}

HarnessMonitor::HarnessMonitor(std::shared_ptr<HarnessStats> stats)
    : HarnessMonitor(std::move(stats), config::MonitoringConfig{}) {}

HarnessMonitor HarnessMonitor::with_new_stats() {
    return HarnessMonitor(std::make_shared<HarnessStats>());
}

std::vector<types::ToolCall> HarnessMonitor::rescue_xml(std::string_view text) const {
    return xml_.rescue(text);
}

Intervention HarnessMonitor::observe_tool(std::string_view name, const Json& arguments) {
    return tool_rep_.evaluate(ToolCallRecord{std::string(name), arguments});
}

std::optional<std::string> HarnessMonitor::intervention_error(Intervention intervention) const {
    switch (intervention) {
        case Intervention::Block: {
            const bool last_is_rebirth = !tool_rep_.buffer().empty() &&
                                         tool_rep_.buffer().back().name == tool_names::TOOL_REBIRTH;
            if (last_is_rebirth) {
                return "TOOL REPETITION DETECTED: Rebirth checkpoint was already applied. You "
                       "cannot invoke rebirth consecutively. Make progress using other tools.";
            }
            return "TOOL REPETITION DETECTED: You have called this tool with identical arguments " +
                   std::to_string(tool_rep_.threshold()) +
                   " times in a row. Stop looping and try an alternative approach.";
        }
        case Intervention::Cut:
            return "TOOL CYCLE DETECTED: You are repeating a loop of tool calls. Step back and "
                   "re-evaluate your plan.";
        case Intervention::None:
            return std::nullopt;
    }
    return std::nullopt;
}

bool HarnessMonitor::feed_text(std::string_view chunk) {
    text_rep_.push(chunk);
    if (!repetition_fired_ && text_rep_.is_repeating()) {
        repetition_fired_ = true;
        if (stats_) {
            stats_->record_repetition_break();
        }
        text_rep_ = RepetitionDetector(text_rep_.threshold(), text_rep_.min_len());
        return true;
    }
    return false;
}

} // namespace marmel::harness::monitor

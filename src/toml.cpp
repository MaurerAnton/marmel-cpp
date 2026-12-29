// SPDX-License-Identifier: AGPL-3.0-only
// Complete TOML 1.0 parser producing a marmel::Json object tree.

#include "marmel/toml.hpp"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <set>
#include <string>
#include <vector>

namespace marmel::toml {

namespace {

bool is_bare_key_char(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
}

bool is_hex_digit(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

void append_utf8(std::string& out, char32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        throw TomlParseError("invalid Unicode scalar value in TOML string");
    }
}

class TomlParser {
public:
    explicit TomlParser(std::string_view src) : src_(src), root_(Json::object()) {
        current_table_ = &root_;
    }

    Json parse() {
        // Strip optional UTF-8 BOM
        if (src_.size() >= 3 &&
            static_cast<unsigned char>(src_[0]) == 0xEF &&
            static_cast<unsigned char>(src_[1]) == 0xBB &&
            static_cast<unsigned char>(src_[2]) == 0xBF) {
            pos_ = 3;
        }

        while (pos_ < src_.size()) {
            skip_ws_and_comments_multiline();
            if (pos_ >= src_.size()) break;

            char c = src_[pos_];
            if (c == '[') {
                if (pos_ + 1 < src_.size() && src_[pos_ + 1] == '[') {
                    parse_array_table_header();
                } else {
                    parse_table_header();
                }
                expect_line_end();
            } else {
                parse_key_value(*current_table_, current_path_);
                expect_line_end();
            }
        }
        return std::move(root_);
    }

private:
    TomlParseError error(const std::string& msg) const {
        return TomlParseError("TOML parse error at line " + std::to_string(line_) + ": " + msg);
    }

    bool eof() const noexcept { return pos_ >= src_.size(); }
    char peek(std::size_t ahead = 0) const noexcept {
        return (pos_ + ahead < src_.size()) ? src_[pos_ + ahead] : '\0';
    }

    char advance() noexcept {
        char c = src_[pos_++];
        if (c == '\n') ++line_;
        return c;
    }

    void skip_inline_ws() noexcept {
        while (!eof() && (src_[pos_] == ' ' || src_[pos_] == '\t')) {
            ++pos_;
        }
    }

    void skip_comment() noexcept {
        if (!eof() && src_[pos_] == '#') {
            while (!eof() && src_[pos_] != '\n') {
                ++pos_;
            }
        }
    }

    void skip_ws_and_comments_multiline() noexcept {
        while (!eof()) {
            char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r') {
                ++pos_;
            } else if (c == '\n') {
                advance();
            } else if (c == '#') {
                skip_comment();
            } else {
                break;
            }
        }
    }

    void expect_line_end() {
        skip_inline_ws();
        skip_comment();
        if (eof()) return;
        if (src_[pos_] == '\r') {
            ++pos_;
            if (!eof() && src_[pos_] == '\n') {
                advance();
                return;
            }
            throw error("bare carriage return not allowed");
        }
        if (src_[pos_] == '\n') {
            advance();
            return;
        }
        throw error(std::string("unexpected trailing token '") + src_[pos_] + "'");
    }

    std::string parse_key_part() {
        skip_inline_ws();
        if (eof()) throw error("expected key");
        char c = src_[pos_];
        if (c == '"') {
            return parse_basic_string(false);
        }
        if (c == '\'') {
            return parse_literal_string(false);
        }
        std::size_t start = pos_;
        while (!eof() && is_bare_key_char(src_[pos_])) {
            ++pos_;
        }
        if (pos_ == start) {
            throw error(std::string("invalid key character '") + c + "'");
        }
        return std::string(src_.substr(start, pos_ - start));
    }

    std::vector<std::string> parse_dotted_key() {
        std::vector<std::string> parts;
        parts.push_back(parse_key_part());
        while (true) {
            skip_inline_ws();
            if (!eof() && src_[pos_] == '.') {
                ++pos_;
                parts.push_back(parse_key_part());
            } else {
                break;
            }
        }
        return parts;
    }

    std::string join_path(const std::vector<std::string>& base,
                          const std::vector<std::string>& extra) const {
        std::string out;
        auto append = [&](const std::string& seg) {
            if (!out.empty()) out.push_back('\x1F');
            out.append(seg);
        };
        for (const auto& s : base) append(s);
        for (const auto& s : extra) append(s);
        return out;
    }

    Json* descend_for_table(const std::vector<std::string>& path, bool is_array_table) {
        Json* cur = &root_;
        for (std::size_t i = 0; i < path.size(); ++i) {
            const std::string& key = path[i];
            bool last = (i + 1 == path.size());
            if (!cur->is_object()) {
                throw error("cannot define table under non-table key '" + key + "'");
            }
            auto& obj = cur->as_object();
            auto it = obj.find(key);
            if (it == obj.end()) {
                if (last && is_array_table) {
                    Json arr = Json::array();
                    arr.push_back(Json::object());
                    auto [ins, _] = obj.emplace(key, std::move(arr));
                    return &ins->second.as_array().back();
                }
                auto [ins, _] = obj.emplace(key, Json::object());
                cur = &ins->second;
            } else {
                Json& existing = it->second;
                if (last) {
                    if (is_array_table) {
                        if (!existing.is_array()) {
                            throw error("cannot redefine key '" + key + "' as array of tables");
                        }
                        existing.push_back(Json::object());
                        return &existing.as_array().back();
                    }
                    if (!existing.is_object()) {
                        throw error("cannot redefine non-table key '" + key + "' as table");
                    }
                    cur = &existing;
                } else {
                    if (existing.is_object()) {
                        cur = &existing;
                    } else if (existing.is_array()) {
                        auto& arr = existing.as_array();
                        if (arr.empty() || !arr.back().is_object()) {
                            throw error("cannot index into non-table array '" + key + "'");
                        }
                        cur = &arr.back();
                    } else {
                        throw error("cannot descend through scalar key '" + key + "'");
                    }
                }
            }
        }
        return cur;
    }

    void parse_table_header() {
        ++pos_; // '['
        auto path = parse_dotted_key();
        skip_inline_ws();
        if (eof() || src_[pos_] != ']') throw error("expected ']' closing table header");
        ++pos_;

        std::string canonical = join_path({}, path);
        if (explicit_tables_.count(canonical)) {
            throw error("duplicate table header");
        }
        explicit_tables_.insert(canonical);
        current_table_ = descend_for_table(path, false);
        current_path_ = std::move(path);
    }

    void parse_array_table_header() {
        pos_ += 2; // "[["
        auto path = parse_dotted_key();
        skip_inline_ws();
        if (pos_ + 1 >= src_.size() || src_[pos_] != ']' || src_[pos_ + 1] != ']') {
            throw error("expected ']]' closing array-of-tables header");
        }
        pos_ += 2;

        std::string prefix = join_path({}, path);
        // Clear explicit subtable registrations under this array-of-tables element
        for (auto it = explicit_tables_.begin(); it != explicit_tables_.end();) {
            if (*it == prefix || (it->size() > prefix.size() &&
                                  it->compare(0, prefix.size(), prefix) == 0 &&
                                  (*it)[prefix.size()] == '\x1F')) {
                it = explicit_tables_.erase(it);
            } else {
                ++it;
            }
        }
        current_table_ = descend_for_table(path, true);
        current_path_ = std::move(path);
    }

    void parse_key_value(Json& table, const std::vector<std::string>& base_path) {
        auto key_parts = parse_dotted_key();
        skip_inline_ws();
        if (eof() || src_[pos_] != '=') throw error("expected '=' after key");
        ++pos_;
        skip_inline_ws();
        Json value = parse_value();

        Json* target = &table;
        for (std::size_t i = 0; i + 1 < key_parts.size(); ++i) {
            const std::string& seg = key_parts[i];
            auto& obj = target->as_object();
            auto it = obj.find(seg);
            if (it == obj.end()) {
                auto [ins, _] = obj.emplace(seg, Json::object());
                target = &ins->second;
            } else if (it->second.is_object()) {
                target = &it->second;
            } else {
                throw error("dotted key '" + seg + "' conflicts with non-table value");
            }
        }
        const std::string& leaf = key_parts.back();
        if (target->contains(leaf)) {
            throw error("duplicate key '" + leaf + "'");
        }
        (void)base_path;
        (*target)[leaf] = std::move(value);
    }

    Json parse_value() {
        skip_inline_ws();
        if (eof()) throw error("expected value");
        char c = src_[pos_];
        if (c == '"') {
            if (peek(1) == '"' && peek(2) == '"') {
                return Json(parse_basic_string(true));
            }
            return Json(parse_basic_string(false));
        }
        if (c == '\'') {
            if (peek(1) == '\'' && peek(2) == '\'') {
                return Json(parse_literal_string(true));
            }
            return Json(parse_literal_string(false));
        }
        if (c == '[') return parse_array();
        if (c == '{') return parse_inline_table();
        if (src_.substr(pos_, 4) == "true" && is_value_delim(peek(4))) {
            pos_ += 4;
            return Json(true);
        }
        if (src_.substr(pos_, 5) == "false" && is_value_delim(peek(5))) {
            pos_ += 5;
            return Json(false);
        }
        return parse_number_or_datetime();
    }

    static bool is_value_delim(char c) noexcept {
        return c == '\0' || c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
               c == '#' || c == ',' || c == ']' || c == '}';
    }

    char32_t parse_hex_escape(std::size_t digits) {
        if (pos_ + digits > src_.size()) throw error("truncated Unicode escape");
        char32_t cp = 0;
        for (std::size_t i = 0; i < digits; ++i) {
            char c = src_[pos_++];
            cp <<= 4;
            if (c >= '0' && c <= '9') cp |= static_cast<char32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') cp |= static_cast<char32_t>(10 + (c - 'a'));
            else if (c >= 'A' && c <= 'F') cp |= static_cast<char32_t>(10 + (c - 'A'));
            else throw error("invalid hex digit in Unicode escape");
        }
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            throw error("invalid Unicode scalar value");
        }
        return cp;
    }

    std::string parse_basic_string(bool multiline) {
        if (multiline) {
            pos_ += 3;
            if (peek() == '\r' && peek(1) == '\n') {
                ++pos_;
                advance();
            } else if (peek() == '\n') {
                advance();
            }
        } else {
            ++pos_;
        }

        std::string out;
        while (!eof()) {
            char c = src_[pos_];
            if (multiline) {
                if (c == '"' && peek(1) == '"' && peek(2) == '"') {
                    pos_ += 3;
                    // Up to two extra quotes are part of content
                    int extra = 0;
                    while (!eof() && src_[pos_] == '"' && extra < 2) {
                        out.push_back('"');
                        ++pos_;
                        ++extra;
                    }
                    return out;
                }
            } else {
                if (c == '"') {
                    ++pos_;
                    return out;
                }
                if (c == '\n' || c == '\r') {
                    throw error("unterminated single-line basic string");
                }
            }

            if (c == '\\') {
                ++pos_;
                if (eof()) throw error("unterminated escape sequence");
                char esc = src_[pos_++];
                switch (esc) {
                    case 'b': out.push_back('\b'); break;
                    case 't': out.push_back('\t'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'r': out.push_back('\r'); break;
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case 'u': append_utf8(out, parse_hex_escape(4)); break;
                    case 'U': append_utf8(out, parse_hex_escape(8)); break;
                    case ' ':
                    case '\t':
                    case '\r':
                    case '\n':
                        if (!multiline) throw error("line-ending backslash only allowed in multiline strings");
                        if (esc == '\n') ++line_;
                        while (!eof() && (src_[pos_] == ' ' || src_[pos_] == '\t' ||
                                          src_[pos_] == '\r' || src_[pos_] == '\n')) {
                            advance();
                        }
                        break;
                    default:
                        throw error(std::string("invalid escape sequence '\\") + esc + "'");
                }
            } else {
                unsigned char uc = static_cast<unsigned char>(c);
                if (uc < 0x20 && c != '\t' && !(multiline && (c == '\n' || c == '\r'))) {
                    throw error("unescaped control character in string");
                }
                if (c == '\r' && peek(1) == '\n') {
                    ++pos_;
                    advance();
                    out.push_back('\n');
                } else {
                    out.push_back(advance());
                }
            }
        }
        throw error("unterminated basic string");
    }

    std::string parse_literal_string(bool multiline) {
        if (multiline) {
            pos_ += 3;
            if (peek() == '\r' && peek(1) == '\n') {
                ++pos_;
                advance();
            } else if (peek() == '\n') {
                advance();
            }
        } else {
            ++pos_;
        }

        std::string out;
        while (!eof()) {
            char c = src_[pos_];
            if (multiline) {
                if (c == '\'' && peek(1) == '\'' && peek(2) == '\'') {
                    pos_ += 3;
                    int extra = 0;
                    while (!eof() && src_[pos_] == '\'' && extra < 2) {
                        out.push_back('\'');
                        ++pos_;
                        ++extra;
                    }
                    return out;
                }
            } else {
                if (c == '\'') {
                    ++pos_;
                    return out;
                }
                if (c == '\n' || c == '\r') {
                    throw error("unterminated single-line literal string");
                }
            }
            unsigned char uc = static_cast<unsigned char>(c);
            if (uc < 0x20 && c != '\t' && !(multiline && (c == '\n' || c == '\r'))) {
                throw error("unescaped control character in literal string");
            }
            if (c == '\r' && peek(1) == '\n') {
                ++pos_;
                advance();
                out.push_back('\n');
            } else {
                out.push_back(advance());
            }
        }
        throw error("unterminated literal string");
    }

    Json parse_array() {
        ++pos_; // '['
        Json::Array arr;
        while (true) {
            skip_ws_and_comments_multiline();
            if (eof()) throw error("unterminated array");
            if (src_[pos_] == ']') {
                ++pos_;
                return Json(std::move(arr));
            }
            arr.push_back(parse_value());
            skip_ws_and_comments_multiline();
            if (eof()) throw error("unterminated array");
            if (src_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (src_[pos_] == ']') {
                ++pos_;
                return Json(std::move(arr));
            }
            throw error("expected ',' or ']' in array");
        }
    }

    Json parse_inline_table() {
        ++pos_; // '{'
        Json obj = Json::object();
        skip_inline_ws();
        if (!eof() && src_[pos_] == '}') {
            ++pos_;
            return obj;
        }
        while (true) {
            skip_inline_ws();
            parse_key_value(obj, {});
            skip_inline_ws();
            if (eof()) throw error("unterminated inline table");
            if (src_[pos_] == ',') {
                ++pos_;
                skip_inline_ws();
                if (!eof() && src_[pos_] == '}') {
                    throw error("trailing comma not allowed in inline table");
                }
                continue;
            }
            if (src_[pos_] == '}') {
                ++pos_;
                return obj;
            }
            throw error("expected ',' or '}' in inline table");
        }
    }

    Json parse_number_or_datetime() {
        std::size_t start = pos_;
        while (!eof() && !is_value_delim(src_[pos_])) {
            ++pos_;
        }
        std::string_view raw = src_.substr(start, pos_ - start);
        if (raw.empty()) throw error("expected value");

        // Special float literals
        if (raw == "inf" || raw == "+inf") return Json(std::numeric_limits<double>::infinity());
        if (raw == "-inf") return Json(-std::numeric_limits<double>::infinity());
        if (raw == "nan" || raw == "+nan" || raw == "-nan") {
            return Json(std::numeric_limits<double>::quiet_NaN());
        }

        // ISO-8601 date / time / datetime -> string representation
        if (raw.size() >= 8 && raw[4] == '-' && raw[7] == '-') {
            // Handle space-separated datetime e.g. 2026-01-01 12:00:00
            return Json(std::string(raw));
        }

        // Validate underscores and strip them
        std::string clean;
        clean.reserve(raw.size());
        for (std::size_t i = 0; i < raw.size(); ++i) {
            char c = raw[i];
            if (c == '_') {
                if (i == 0 || i + 1 == raw.size()) {
                    throw error("leading or trailing underscore in number");
                }
                char prev = raw[i - 1];
                char next = raw[i + 1];
                if (!is_hex_digit(prev) || !is_hex_digit(next)) {
                    throw error("underscore must be surrounded by digits");
                }
                continue;
            }
            clean.push_back(c);
        }

        // Base-prefixed integers (0x, 0o, 0b)
        if (clean.size() >= 3 && clean[0] == '0' &&
            (clean[1] == 'x' || clean[1] == 'o' || clean[1] == 'b')) {
            int base = (clean[1] == 'x') ? 16 : (clean[1] == 'o' ? 8 : 2);
            std::uint64_t uv = 0;
            const char* p = clean.data() + 2;
            const char* end = clean.data() + clean.size();
            auto [ptr, ec] = std::from_chars(p, end, uv, base);
            if (ec != std::errc() || ptr != end) {
                throw error("invalid base-prefixed integer '" + std::string(raw) + "'");
            }
            return Json(static_cast<unsigned long long>(uv));
        }

        bool is_float = (clean.find('.') != std::string::npos ||
                         clean.find('e') != std::string::npos ||
                         clean.find('E') != std::string::npos);

        if (!is_float) {
            std::string_view sv = clean;
            bool neg = false;
            if (!sv.empty() && (sv[0] == '+' || sv[0] == '-')) {
                neg = (sv[0] == '-');
                sv.remove_prefix(1);
            }
            if (sv.empty() || (sv.size() > 1 && sv[0] == '0')) {
                throw error("invalid integer '" + std::string(raw) + "'");
            }
            if (neg) {
                std::string neg_s = "-" + std::string(sv);
                std::int64_t iv = 0;
                auto [ptr, ec] = std::from_chars(neg_s.data(), neg_s.data() + neg_s.size(), iv);
                if (ec != std::errc() || ptr != neg_s.data() + neg_s.size()) {
                    throw error("integer out of range '" + std::string(raw) + "'");
                }
                return Json(static_cast<long long>(iv));
            }
            std::uint64_t uv = 0;
            auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), uv);
            if (ec != std::errc() || ptr != sv.data() + sv.size()) {
                throw error("integer out of range '" + std::string(raw) + "'");
            }
            return Json(static_cast<unsigned long long>(uv));
        }

        char* end_ptr = nullptr;
        double dv = std::strtod(clean.c_str(), &end_ptr);
        if (!end_ptr || static_cast<std::size_t>(end_ptr - clean.c_str()) != clean.size() ||
            !std::isfinite(dv)) {
            throw error("invalid float '" + std::string(raw) + "'");
        }
        return Json(dv);
    }

    std::string_view src_;
    std::size_t pos_ = 0;
    std::size_t line_ = 1;
    Json root_;
    Json* current_table_ = nullptr;
    std::vector<std::string> current_path_;
    std::set<std::string> explicit_tables_;
};

} // namespace

Json parse(std::string_view input) {
    TomlParser parser(input);
    return parser.parse();
}

} // namespace marmel::toml

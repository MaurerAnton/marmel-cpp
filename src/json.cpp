// SPDX-License-Identifier: AGPL-3.0-only
// Full RFC 8259 JSON value, parser, and serializer preserving exact signed
// int64, unsigned uint64, and double semantics (matching serde_json).

#include "marmel/json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace marmel {

namespace {

const std::string kEmptyString;
const Json::Array kEmptyArray;
const Json::Object kEmptyObject;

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
        // Replacement character U+FFFD
        out.append("\xEF\xBF\xBD");
    }
}

void write_escaped_string(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out.append(buf);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

void format_double(std::string& out, double v) {
    if (!std::isfinite(v)) {
        out.append("null");
        return;
    }
    char buf[64];
    int len = std::snprintf(buf, sizeof(buf), "%.17g", v);
    if (len <= 0) {
        out.append("0.0");
        return;
    }
    std::string s(buf, static_cast<std::size_t>(len));
    // Ensure a floating-point JSON number always has '.' or 'e'/'E' so it round-trips as Double.
    if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
        s.find('E') == std::string::npos) {
        s.append(".0");
    }
    out.append(s);
}

void dump_impl(const Json& j, std::string& out, int indent_spaces, int depth) {
    switch (j.type()) {
        case Json::Type::Null:
            out.append("null");
            return;
        case Json::Type::Bool:
            out.append(j.as_bool() ? "true" : "false");
            return;
        case Json::Type::Int:
            out.append(std::to_string(j.as_i64()));
            return;
        case Json::Type::Uint:
            out.append(std::to_string(j.as_u64()));
            return;
        case Json::Type::Double:
            format_double(out, j.as_double());
            return;
        case Json::Type::String:
            write_escaped_string(out, j.as_string());
            return;
        case Json::Type::Array: {
            const auto& arr = j.as_array();
            if (arr.empty()) {
                out.append("[]");
                return;
            }
            out.push_back('[');
            for (std::size_t i = 0; i < arr.size(); ++i) {
                if (i > 0) out.push_back(',');
                if (indent_spaces > 0) {
                    out.push_back('\n');
                    out.append(static_cast<std::size_t>((depth + 1) * indent_spaces), ' ');
                }
                dump_impl(arr[i], out, indent_spaces, depth + 1);
            }
            if (indent_spaces > 0) {
                out.push_back('\n');
                out.append(static_cast<std::size_t>(depth * indent_spaces), ' ');
            }
            out.push_back(']');
            return;
        }
        case Json::Type::Object: {
            const auto& obj = j.as_object();
            if (obj.empty()) {
                out.append("{}");
                return;
            }
            out.push_back('{');
            bool first = true;
            for (const auto& [k, v] : obj) {
                if (!first) out.push_back(',');
                first = false;
                if (indent_spaces > 0) {
                    out.push_back('\n');
                    out.append(static_cast<std::size_t>((depth + 1) * indent_spaces), ' ');
                }
                write_escaped_string(out, k);
                out.append(indent_spaces > 0 ? ": " : ":");
                dump_impl(v, out, indent_spaces, depth + 1);
            }
            if (indent_spaces > 0) {
                out.push_back('\n');
                out.append(static_cast<std::size_t>(depth * indent_spaces), ' ');
            }
            out.push_back('}');
            return;
        }
    }
}

class Parser {
public:
    explicit Parser(std::string_view src) : src_(src) {}

    Json parse_root() {
        skip_ws();
        Json v = parse_value(0);
        skip_ws();
        if (pos_ != src_.size()) {
            throw error("trailing characters after JSON value");
        }
        return v;
    }

private:
    static constexpr int kMaxDepth = 512;

    JsonParseError error(const std::string& msg) const {
        return JsonParseError(msg + " at byte " + std::to_string(pos_));
    }

    void skip_ws() {
        while (pos_ < src_.size()) {
            char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    char peek() const {
        if (pos_ >= src_.size()) throw error("unexpected end of JSON input");
        return src_[pos_];
    }

    char next() {
        char c = peek();
        ++pos_;
        return c;
    }

    Json parse_value(int depth) {
        if (depth > kMaxDepth) throw error("JSON nesting depth exceeded");
        skip_ws();
        char c = peek();
        switch (c) {
            case 'n': return parse_null();
            case 't': return parse_true();
            case 'f': return parse_false();
            case '"': return Json(parse_string());
            case '[': return parse_array(depth + 1);
            case '{': return parse_object(depth + 1);
            default:
                if (c == '-' || (c >= '0' && c <= '9')) {
                    return parse_number();
                }
                throw error(std::string("unexpected character '") + c + "'");
        }
    }

    Json parse_null() {
        if (src_.substr(pos_, 4) != "null") throw error("invalid literal (expected null)");
        pos_ += 4;
        return Json(nullptr);
    }

    Json parse_true() {
        if (src_.substr(pos_, 4) != "true") throw error("invalid literal (expected true)");
        pos_ += 4;
        return Json(true);
    }

    Json parse_false() {
        if (src_.substr(pos_, 5) != "false") throw error("invalid literal (expected false)");
        pos_ += 5;
        return Json(false);
    }

    std::uint16_t parse_hex4() {
        if (pos_ + 4 > src_.size()) throw error("truncated \\uXXXX escape");
        std::uint16_t val = 0;
        for (int i = 0; i < 4; ++i) {
            char c = src_[pos_++];
            val = static_cast<std::uint16_t>(val << 4);
            if (c >= '0' && c <= '9') {
                val |= static_cast<std::uint16_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                val |= static_cast<std::uint16_t>(10 + (c - 'a'));
            } else if (c >= 'A' && c <= 'F') {
                val |= static_cast<std::uint16_t>(10 + (c - 'A'));
            } else {
                throw error("invalid hex digit in \\uXXXX escape");
            }
        }
        return val;
    }

    std::string parse_string() {
        if (next() != '"') throw error("expected '\"'");
        std::string out;
        while (pos_ < src_.size()) {
            unsigned char uc = static_cast<unsigned char>(src_[pos_++]);
            if (uc == '"') {
                return out;
            }
            if (uc < 0x20) {
                throw error("unescaped control character in JSON string");
            }
            if (uc == '\\') {
                char esc = next();
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        std::uint16_t u1 = parse_hex4();
                        if (u1 >= 0xD800 && u1 <= 0xDBFF) {
                            if (pos_ + 2 > src_.size() || src_[pos_] != '\\' || src_[pos_ + 1] != 'u') {
                                throw error("lone high surrogate in JSON string");
                            }
                            pos_ += 2;
                            std::uint16_t u2 = parse_hex4();
                            if (u2 < 0xDC00 || u2 > 0xDFFF) {
                                throw error("invalid low surrogate in JSON string");
                            }
                            char32_t cp = 0x10000u +
                                          ((static_cast<char32_t>(u1 - 0xD800u) << 10) |
                                           static_cast<char32_t>(u2 - 0xDC00u));
                            append_utf8(out, cp);
                        } else if (u1 >= 0xDC00 && u1 <= 0xDFFF) {
                            throw error("lone low surrogate in JSON string");
                        } else {
                            append_utf8(out, static_cast<char32_t>(u1));
                        }
                        break;
                    }
                    default:
                        throw error(std::string("invalid escape '\\") + esc + "'");
                }
            } else {
                out.push_back(static_cast<char>(uc));
            }
        }
        throw error("unterminated JSON string");
    }

    Json parse_number() {
        std::size_t start = pos_;
        bool neg = false;
        if (src_[pos_] == '-') {
            neg = true;
            ++pos_;
            if (pos_ >= src_.size()) throw error("incomplete negative number");
        }
        if (src_[pos_] == '0') {
            ++pos_;
            if (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                throw error("leading zero in JSON number");
            }
        } else if (src_[pos_] >= '1' && src_[pos_] <= '9') {
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        } else {
            throw error("invalid digit in JSON number");
        }

        bool is_float = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                throw error("expected digit after decimal point");
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                throw error("expected digit in exponent");
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        }

        std::string_view token = src_.substr(start, pos_ - start);
        if (!is_float) {
            if (neg) {
                std::int64_t iv = 0;
                auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), iv);
                if (ec == std::errc() && ptr == token.data() + token.size()) {
                    return Json(static_cast<long long>(iv));
                }
            } else {
                std::uint64_t uv = 0;
                auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), uv);
                if (ec == std::errc() && ptr == token.data() + token.size()) {
                    return Json(static_cast<unsigned long long>(uv));
                }
            }
        }

        std::string copy(token);
        char* end_ptr = nullptr;
        double dv = std::strtod(copy.c_str(), &end_ptr);
        if (!end_ptr || static_cast<std::size_t>(end_ptr - copy.c_str()) != copy.size() ||
            !std::isfinite(dv)) {
            throw error("number out of range");
        }
        return Json(dv);
    }

    Json parse_array(int depth) {
        ++pos_; // skip '['
        Json::Array arr;
        skip_ws();
        if (peek() == ']') {
            ++pos_;
            return Json(std::move(arr));
        }
        while (true) {
            arr.push_back(parse_value(depth));
            skip_ws();
            char c = next();
            if (c == ']') break;
            if (c != ',') throw error("expected ',' or ']' in JSON array");
        }
        return Json(std::move(arr));
    }

    Json parse_object(int depth) {
        ++pos_; // skip '{'
        Json::Object obj;
        skip_ws();
        if (peek() == '}') {
            ++pos_;
            return Json(std::move(obj));
        }
        while (true) {
            skip_ws();
            if (peek() != '"') throw error("expected string key in JSON object");
            std::string key = parse_string();
            skip_ws();
            if (next() != ':') throw error("expected ':' after JSON object key");
            Json val = parse_value(depth);
            obj[std::move(key)] = std::move(val);
            skip_ws();
            char c = next();
            if (c == '}') break;
            if (c != ',') throw error("expected ',' or '}' in JSON object");
        }
        return Json(std::move(obj));
    }

    std::string_view src_;
    std::size_t pos_ = 0;
};

} // namespace

Json::Json(const Json& other)
    : type_(other.type_),
      bool_val_(other.bool_val_),
      int_val_(other.int_val_),
      uint_val_(other.uint_val_),
      double_val_(other.double_val_),
      str_val_(other.str_val_) {
    if (other.arr_val_) {
        arr_val_ = std::make_shared<Array>(*other.arr_val_);
    }
    if (other.obj_val_) {
        obj_val_ = std::make_shared<Object>(*other.obj_val_);
    }
}

Json& Json::operator=(const Json& other) {
    if (this == &other) return *this;
    type_ = other.type_;
    bool_val_ = other.bool_val_;
    int_val_ = other.int_val_;
    uint_val_ = other.uint_val_;
    double_val_ = other.double_val_;
    str_val_ = other.str_val_;
    arr_val_ = other.arr_val_ ? std::make_shared<Array>(*other.arr_val_) : nullptr;
    obj_val_ = other.obj_val_ ? std::make_shared<Object>(*other.obj_val_) : nullptr;
    return *this;
}

Json Json::array(std::initializer_list<Json> items) {
    return Json(Array(items));
}

Json Json::object(std::initializer_list<std::pair<std::string, Json>> items) {
    Object obj;
    for (const auto& [k, v] : items) {
        obj[k] = v;
    }
    return Json(std::move(obj));
}

bool Json::is_i64() const noexcept {
    if (type_ == Type::Int) return true;
    if (type_ == Type::Uint) {
        return uint_val_ <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    }
    return false;
}

std::optional<bool> Json::as_bool_opt() const noexcept {
    if (type_ == Type::Bool) return bool_val_;
    return std::nullopt;
}

std::optional<std::uint64_t> Json::as_u64_opt() const noexcept {
    if (type_ == Type::Uint) return uint_val_;
    if (type_ == Type::Int && int_val_ >= 0) return static_cast<std::uint64_t>(int_val_);
    return std::nullopt;
}

std::optional<std::int64_t> Json::as_i64_opt() const noexcept {
    if (type_ == Type::Int) return int_val_;
    if (type_ == Type::Uint &&
        uint_val_ <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return static_cast<std::int64_t>(uint_val_);
    }
    return std::nullopt;
}

std::optional<double> Json::as_f64_opt() const noexcept {
    if (type_ == Type::Double) return double_val_;
    if (type_ == Type::Int) return static_cast<double>(int_val_);
    if (type_ == Type::Uint) return static_cast<double>(uint_val_);
    return std::nullopt;
}

std::optional<std::string_view> Json::as_str_opt() const noexcept {
    if (type_ == Type::String) return std::string_view(str_val_);
    return std::nullopt;
}

const std::string& Json::as_string() const {
    if (type_ == Type::String) return str_val_;
    return kEmptyString;
}

std::string Json::as_string_or(std::string_view fallback) const {
    if (type_ == Type::String) return str_val_;
    return std::string(fallback);
}

const Json::Array& Json::as_array() const {
    if (type_ == Type::Array && arr_val_) return *arr_val_;
    return kEmptyArray;
}

Json::Array& Json::as_array() {
    if (type_ != Type::Array || !arr_val_) {
        throw std::runtime_error("Json value is not an array");
    }
    return *arr_val_;
}

const Json::Object& Json::as_object() const {
    if (type_ == Type::Object && obj_val_) return *obj_val_;
    return kEmptyObject;
}

Json::Object& Json::as_object() {
    if (type_ != Type::Object || !obj_val_) {
        throw std::runtime_error("Json value is not an object");
    }
    return *obj_val_;
}

bool Json::contains(const std::string& key) const noexcept {
    if (type_ != Type::Object || !obj_val_) return false;
    return obj_val_->find(key) != obj_val_->end();
}

const Json* Json::get(const std::string& key) const noexcept {
    if (type_ != Type::Object || !obj_val_) return nullptr;
    auto it = obj_val_->find(key);
    return it == obj_val_->end() ? nullptr : &it->second;
}

Json* Json::get_mut(const std::string& key) noexcept {
    if (type_ != Type::Object || !obj_val_) return nullptr;
    auto it = obj_val_->find(key);
    return it == obj_val_->end() ? nullptr : &it->second;
}

const Json& Json::at(const std::string& key) const {
    if (type_ != Type::Object || !obj_val_) {
        throw std::out_of_range("Json::at(key): not an object");
    }
    return obj_val_->at(key);
}

const Json& Json::at(std::size_t idx) const {
    if (type_ != Type::Array || !arr_val_) {
        throw std::out_of_range("Json::at(index): not an array");
    }
    return arr_val_->at(idx);
}

std::size_t Json::size() const noexcept {
    if (type_ == Type::Array && arr_val_) return arr_val_->size();
    if (type_ == Type::Object && obj_val_) return obj_val_->size();
    if (type_ == Type::String) return str_val_.size();
    return 0;
}

Json Json::value(const std::string& key, const Json& fallback) const {
    if (const Json* p = get(key)) return *p;
    return fallback;
}

std::string Json::str_or(const std::string& key, std::string_view fallback) const {
    if (const Json* p = get(key); p && p->is_string()) return p->as_string();
    return std::string(fallback);
}

Json& Json::operator[](const std::string& key) {
    if (type_ != Type::Object || !obj_val_) {
        type_ = Type::Object;
        obj_val_ = std::make_shared<Object>();
        arr_val_.reset();
        str_val_.clear();
    }
    return (*obj_val_)[key];
}

void Json::push_back(Json item) {
    if (type_ != Type::Array || !arr_val_) {
        type_ = Type::Array;
        arr_val_ = std::make_shared<Array>();
        obj_val_.reset();
        str_val_.clear();
    }
    arr_val_->push_back(std::move(item));
}

void Json::erase(const std::string& key) {
    if (type_ == Type::Object && obj_val_) {
        obj_val_->erase(key);
    }
}

bool Json::operator==(const Json& o) const {
    if (is_number() && o.is_number()) {
        if (is_integer() && o.is_integer()) {
            if (is_u64() && o.is_u64()) return as_u64() == o.as_u64();
            if (is_i64() && o.is_i64()) return as_i64() == o.as_i64();
            return false;
        }
        return as_double() == o.as_double();
    }
    if (type_ != o.type_) return false;
    switch (type_) {
        case Type::Null: return true;
        case Type::Bool: return bool_val_ == o.bool_val_;
        case Type::Int: return int_val_ == o.int_val_;
        case Type::Uint: return uint_val_ == o.uint_val_;
        case Type::Double: return double_val_ == o.double_val_;
        case Type::String: return str_val_ == o.str_val_;
        case Type::Array: return as_array() == o.as_array();
        case Type::Object: return as_object() == o.as_object();
    }
    return false;
}

std::string Json::dump() const {
    std::string out;
    dump_impl(*this, out, 0, 0);
    return out;
}

std::string Json::dump_pretty(int indent_spaces) const {
    std::string out;
    dump_impl(*this, out, indent_spaces > 0 ? indent_spaces : 2, 0);
    return out;
}

Json Json::parse(std::string_view text) {
    Parser p(text);
    return p.parse_root();
}

std::optional<Json> Json::try_parse(std::string_view text, std::string* err_out) noexcept {
    try {
        return parse(text);
    } catch (const std::exception& ex) {
        if (err_out) *err_out = ex.what();
        return std::nullopt;
    }
}

Json Json::parse_or_string(std::string_view text) {
    if (auto parsed = try_parse(text)) {
        return *parsed;
    }
    return Json(text);
}

} // namespace marmel

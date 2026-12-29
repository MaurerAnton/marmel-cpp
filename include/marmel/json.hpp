// SPDX-License-Identifier: AGPL-3.0-only
// Full RFC 8259 JSON value, parser, and serializer for marmel-cpp.
// Preserves exact signed int64, unsigned uint64, and double representations
// matching serde_json's as_u64() / as_i64() / as_f64() semantics.
#pragma once

#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace marmel {

class JsonParseError : public std::runtime_error {
public:
    explicit JsonParseError(const std::string& msg) : std::runtime_error(msg) {}
};

class Json {
public:
    enum class Type { Null, Bool, Int, Uint, Double, String, Array, Object };
    using Array = std::vector<Json>;
    using Object = std::map<std::string, Json>;

    Json() noexcept : type_(Type::Null) {}
    Json(std::nullptr_t) noexcept : type_(Type::Null) {}
    Json(bool b) noexcept : type_(Type::Bool), bool_val_(b) {}
    Json(int v) noexcept : type_(v >= 0 ? Type::Uint : Type::Int), int_val_(v), uint_val_(v >= 0 ? static_cast<std::uint64_t>(v) : 0) {}
    Json(long v) noexcept : type_(v >= 0 ? Type::Uint : Type::Int), int_val_(static_cast<std::int64_t>(v)), uint_val_(v >= 0 ? static_cast<std::uint64_t>(v) : 0) {}
    Json(long long v) noexcept : type_(v >= 0 ? Type::Uint : Type::Int), int_val_(static_cast<std::int64_t>(v)), uint_val_(v >= 0 ? static_cast<std::uint64_t>(v) : 0) {}
    Json(unsigned int v) noexcept : type_(Type::Uint), uint_val_(v) {}
    Json(unsigned long v) noexcept : type_(Type::Uint), uint_val_(static_cast<std::uint64_t>(v)) {}
    Json(unsigned long long v) noexcept : type_(Type::Uint), uint_val_(static_cast<std::uint64_t>(v)) {}
    Json(float v) noexcept : type_(Type::Double), double_val_(static_cast<double>(v)) {}
    Json(double v) noexcept : type_(Type::Double), double_val_(v) {}
    Json(const char* s) : type_(Type::String), str_val_(s ? s : "") {}
    Json(std::string_view s) : type_(Type::String), str_val_(s) {}
    Json(const std::string& s) : type_(Type::String), str_val_(s) {}
    Json(std::string&& s) noexcept : type_(Type::String), str_val_(std::move(s)) {}
    Json(const Array& a) : type_(Type::Array), arr_val_(std::make_shared<Array>(a)) {}
    Json(Array&& a) : type_(Type::Array), arr_val_(std::make_shared<Array>(std::move(a))) {}
    Json(const Object& o) : type_(Type::Object), obj_val_(std::make_shared<Object>(o)) {}
    Json(Object&& o) : type_(Type::Object), obj_val_(std::make_shared<Object>(std::move(o))) {}

    // Deep-copy semantics so mutating a copy never mutates another Json value.
    Json(const Json& other);
    Json(Json&& other) noexcept = default;
    Json& operator=(const Json& other);
    Json& operator=(Json&& other) noexcept = default;
    ~Json() = default;

    static Json array(std::initializer_list<Json> items = {});
    static Json object(std::initializer_list<std::pair<std::string, Json>> items = {});

    Type type() const noexcept { return type_; }
    bool is_null() const noexcept { return type_ == Type::Null; }
    bool is_bool() const noexcept { return type_ == Type::Bool; }
    bool is_number() const noexcept {
        return type_ == Type::Int || type_ == Type::Uint || type_ == Type::Double;
    }
    bool is_integer() const noexcept { return type_ == Type::Int || type_ == Type::Uint; }
    bool is_u64() const noexcept {
        return type_ == Type::Uint || (type_ == Type::Int && int_val_ >= 0);
    }
    bool is_i64() const noexcept;
    bool is_f64() const noexcept { return is_number(); }
    bool is_string() const noexcept { return type_ == Type::String; }
    bool is_array() const noexcept { return type_ == Type::Array; }
    bool is_object() const noexcept { return type_ == Type::Object; }

    // Exact serde_json-compatible optional extractors:
    // Note: as_u64_opt() and as_i64_opt() return nullopt for floating-point numbers (like 5.0 or 2.5).
    std::optional<bool> as_bool_opt() const noexcept;
    std::optional<std::uint64_t> as_u64_opt() const noexcept;
    std::optional<std::int64_t> as_i64_opt() const noexcept;
    std::optional<double> as_f64_opt() const noexcept;
    std::optional<std::string_view> as_str_opt() const noexcept;

    bool as_bool(bool fallback = false) const noexcept { return as_bool_opt().value_or(fallback); }
    std::uint64_t as_u64(std::uint64_t fallback = 0) const noexcept { return as_u64_opt().value_or(fallback); }
    std::int64_t as_i64(std::int64_t fallback = 0) const noexcept { return as_i64_opt().value_or(fallback); }
    double as_double(double fallback = 0.0) const noexcept { return as_f64_opt().value_or(fallback); }

    const std::string& as_string() const;
    std::string as_string_or(std::string_view fallback) const;
    const Array& as_array() const;
    Array& as_array();
    const Object& as_object() const;
    Object& as_object();

    bool contains(const std::string& key) const noexcept;
    const Json* get(const std::string& key) const noexcept;
    Json* get_mut(const std::string& key) noexcept;
    const Json& at(const std::string& key) const;
    const Json& at(std::size_t idx) const;
    std::size_t size() const noexcept;
    bool empty() const noexcept { return size() == 0; }

    Json value(const std::string& key, const Json& fallback) const;
    std::string str_or(const std::string& key, std::string_view fallback) const;

    Json& operator[](const std::string& key);
    void push_back(Json item);
    void erase(const std::string& key);

    bool operator==(const Json& o) const;
    bool operator!=(const Json& o) const { return !(*this == o); }

    std::string dump() const;
    std::string dump_pretty(int indent_spaces = 2) const;

    static Json parse(std::string_view text);
    static std::optional<Json> try_parse(std::string_view text, std::string* err_out = nullptr) noexcept;
    static Json parse_or_string(std::string_view text);

private:
    Type type_ = Type::Null;
    bool bool_val_ = false;
    std::int64_t int_val_ = 0;
    std::uint64_t uint_val_ = 0;
    double double_val_ = 0.0;
    std::string str_val_;
    std::shared_ptr<Array> arr_val_;
    std::shared_ptr<Object> obj_val_;
};

} // namespace marmel

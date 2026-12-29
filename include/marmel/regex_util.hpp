// SPDX-License-Identifier: AGPL-3.0-only
// PCRE2-8 backed UTF-8 regular expression engine with Rust-compatible syntax
// ((?i), (?m), (?s), named/numbered captures, ${1}/${name} and $$ expansion).
#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace marmel::regex {

class RegexError : public std::runtime_error {
public:
    explicit RegexError(const std::string& msg) : std::runtime_error(msg) {}
};

struct Match {
    std::size_t start = 0;
    std::size_t end = 0;
    std::string_view text;
};

struct Captures {
    std::vector<std::optional<Match>> groups; // index 0 is full match
    std::vector<std::pair<std::string, std::size_t>> named;

    std::optional<Match> get(std::size_t index) const;
    std::optional<Match> name(std::string_view group_name) const;
};

class Regex {
public:
    explicit Regex(std::string_view pattern);
    ~Regex();
    Regex(const Regex&) = delete;
    Regex& operator=(const Regex&) = delete;
    Regex(Regex&& other) noexcept;
    Regex& operator=(Regex&& other) noexcept;

    /// Compile pattern or return error message without throwing.
    static std::optional<Regex> compile(std::string_view pattern, std::string* error_out = nullptr);

    const std::string& pattern() const noexcept { return pattern_; }

    bool is_match(std::string_view text) const;
    std::optional<Match> find(std::string_view text, std::size_t start_offset = 0) const;
    std::vector<Match> find_all(std::string_view text) const;
    std::optional<Captures> captures(std::string_view text, std::size_t start_offset = 0) const;
    std::vector<Captures> captures_all(std::string_view text) const;

    /// Rust regex crate-compatible replacement: supports $0, $1, ${1}, $name,
    /// ${name}, and $$ for a literal '$'. Returns (replaced_string, match_count).
    std::pair<std::string, std::size_t> replace_all_counted(
        std::string_view text, std::string_view replacement) const;

    std::string replace_all(std::string_view text, std::string_view replacement) const {
        return replace_all_counted(text, replacement).first;
    }

    /// Escape all regex metacharacters in literal text.
    static std::string escape(std::string_view literal);

    struct Impl;

private:
    std::string pattern_;
    std::unique_ptr<Impl> impl_;
};

/// Expand a Rust-style replacement template against one Captures object.
std::string expand_replacement(std::string_view replacement, const Captures& caps);

} // namespace marmel::regex

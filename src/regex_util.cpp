// SPDX-License-Identifier: AGPL-3.0-only
// PCRE2-8 backed UTF-8 regular expression engine with Rust-compatible syntax
// and replacement expansion.

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include "marmel/regex_util.hpp"

#include <cctype>
#include <cstring>

namespace marmel::regex {

struct Regex::Impl {
    pcre2_code* code = nullptr;
    std::vector<std::pair<std::string, std::size_t>> named_groups;

    ~Impl() {
        if (code) {
            pcre2_code_free(code);
        }
    }
};

namespace {

std::string pcre2_error_message(int error_code) {
    PCRE2_UCHAR buf[256];
    int len = pcre2_get_error_message(error_code, buf, sizeof(buf));
    if (len < 0) {
        return "PCRE2 error code " + std::to_string(error_code);
    }
    return std::string(reinterpret_cast<const char*>(buf), static_cast<std::size_t>(len));
}

std::unique_ptr<Regex::Impl> compile_impl(std::string_view pattern, std::string* err_out) {
    int err_code = 0;
    PCRE2_SIZE err_offset = 0;
    uint32_t options = PCRE2_UTF | PCRE2_UCP;
    pcre2_code* code = pcre2_compile(
        reinterpret_cast<PCRE2_SPTR>(pattern.data()),
        static_cast<PCRE2_SIZE>(pattern.size()),
        options,
        &err_code,
        &err_offset,
        nullptr);
    if (!code) {
        if (err_out) {
            *err_out = "regex compile error at offset " + std::to_string(err_offset) + ": " +
                       pcre2_error_message(err_code);
        }
        return nullptr;
    }
    (void)pcre2_jit_compile(code, PCRE2_JIT_COMPLETE);

    auto impl = std::make_unique<Regex::Impl>();
    impl->code = code;

    uint32_t name_count = 0;
    uint32_t entry_size = 0;
    PCRE2_SPTR name_table = nullptr;
    pcre2_pattern_info(code, PCRE2_INFO_NAMECOUNT, &name_count);
    if (name_count > 0) {
        pcre2_pattern_info(code, PCRE2_INFO_NAMEENTRYSIZE, &entry_size);
        pcre2_pattern_info(code, PCRE2_INFO_NAMETABLE, &name_table);
        for (uint32_t i = 0; i < name_count; ++i) {
            PCRE2_SPTR entry = name_table + static_cast<std::size_t>(i) * entry_size;
            std::size_t group_num = (static_cast<std::size_t>(entry[0]) << 8) |
                                    static_cast<std::size_t>(entry[1]);
            const char* name_ptr = reinterpret_cast<const char*>(entry + 2);
            impl->named_groups.emplace_back(std::string(name_ptr), group_num);
        }
    }
    return impl;
}

bool is_ident_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

std::size_t advance_one_utf8_char(std::string_view text, std::size_t offset) noexcept {
    if (offset >= text.size()) return text.size();
    ++offset;
    while (offset < text.size() &&
           (static_cast<unsigned char>(text[offset]) & 0xC0) == 0x80) {
        ++offset;
    }
    return offset;
}

} // namespace

std::optional<Match> Captures::get(std::size_t index) const {
    if (index >= groups.size()) return std::nullopt;
    return groups[index];
}

std::optional<Match> Captures::name(std::string_view group_name) const {
    for (const auto& [k, idx] : named) {
        if (k == group_name) {
            return get(idx);
        }
    }
    return std::nullopt;
}

Regex::Regex(std::string_view pattern) : pattern_(pattern) {
    std::string err;
    impl_ = compile_impl(pattern, &err);
    if (!impl_) {
        throw RegexError(err);
    }
}

Regex::~Regex() = default;
Regex::Regex(Regex&& other) noexcept = default;
Regex& Regex::operator=(Regex&& other) noexcept = default;

std::optional<Regex> Regex::compile(std::string_view pattern, std::string* error_out) {
    try {
        return Regex(pattern);
    } catch (const RegexError& err) {
        if (error_out) *error_out = err.what();
        return std::nullopt;
    }
}

bool Regex::is_match(std::string_view text) const {
    return find(text, 0).has_value();
}

std::optional<Match> Regex::find(std::string_view text, std::size_t start_offset) const {
    if (!impl_ || !impl_->code || start_offset > text.size()) return std::nullopt;
    pcre2_match_data* md = pcre2_match_data_create_from_pattern(impl_->code, nullptr);
    if (!md) return std::nullopt;
    int rc = pcre2_match(
        impl_->code,
        reinterpret_cast<PCRE2_SPTR>(text.data()),
        static_cast<PCRE2_SIZE>(text.size()),
        static_cast<PCRE2_SIZE>(start_offset),
        0,
        md,
        nullptr);
    if (rc < 0) {
        pcre2_match_data_free(md);
        return std::nullopt;
    }
    PCRE2_SIZE* ov = pcre2_get_ovector_pointer(md);
    std::size_t s = static_cast<std::size_t>(ov[0]);
    std::size_t e = static_cast<std::size_t>(ov[1]);
    pcre2_match_data_free(md);
    return Match{s, e, text.substr(s, e - s)};
}

std::vector<Match> Regex::find_all(std::string_view text) const {
    std::vector<Match> out;
    if (!impl_ || !impl_->code) return out;
    pcre2_match_data* md = pcre2_match_data_create_from_pattern(impl_->code, nullptr);
    if (!md) return out;

    std::size_t offset = 0;
    while (offset <= text.size()) {
        int rc = pcre2_match(
            impl_->code,
            reinterpret_cast<PCRE2_SPTR>(text.data()),
            static_cast<PCRE2_SIZE>(text.size()),
            static_cast<PCRE2_SIZE>(offset),
            0,
            md,
            nullptr);
        if (rc < 0) break;
        PCRE2_SIZE* ov = pcre2_get_ovector_pointer(md);
        std::size_t s = static_cast<std::size_t>(ov[0]);
        std::size_t e = static_cast<std::size_t>(ov[1]);
        out.push_back(Match{s, e, text.substr(s, e - s)});
        if (e == s) {
            if (e >= text.size()) break;
            offset = advance_one_utf8_char(text, e);
        } else {
            offset = e;
        }
    }
    pcre2_match_data_free(md);
    return out;
}

std::optional<Captures> Regex::captures(std::string_view text, std::size_t start_offset) const {
    if (!impl_ || !impl_->code || start_offset > text.size()) return std::nullopt;
    pcre2_match_data* md = pcre2_match_data_create_from_pattern(impl_->code, nullptr);
    if (!md) return std::nullopt;
    int rc = pcre2_match(
        impl_->code,
        reinterpret_cast<PCRE2_SPTR>(text.data()),
        static_cast<PCRE2_SIZE>(text.size()),
        static_cast<PCRE2_SIZE>(start_offset),
        0,
        md,
        nullptr);
    if (rc < 0) {
        pcre2_match_data_free(md);
        return std::nullopt;
    }
    uint32_t cap_count = 0;
    pcre2_pattern_info(impl_->code, PCRE2_INFO_CAPTURECOUNT, &cap_count);
    PCRE2_SIZE* ov = pcre2_get_ovector_pointer(md);

    Captures caps;
    caps.groups.resize(static_cast<std::size_t>(cap_count) + 1);
    caps.named = impl_->named_groups;
    for (int i = 0; i < rc; ++i) {
        PCRE2_SIZE s = ov[2 * i];
        PCRE2_SIZE e = ov[2 * i + 1];
        if (s != PCRE2_UNSET && e != PCRE2_UNSET && s <= e && e <= text.size()) {
            caps.groups[static_cast<std::size_t>(i)] =
                Match{static_cast<std::size_t>(s), static_cast<std::size_t>(e),
                      text.substr(static_cast<std::size_t>(s), static_cast<std::size_t>(e - s))};
        }
    }
    pcre2_match_data_free(md);
    return caps;
}

std::vector<Captures> Regex::captures_all(std::string_view text) const {
    std::vector<Captures> out;
    if (!impl_ || !impl_->code) return out;
    std::size_t offset = 0;
    while (offset <= text.size()) {
        auto caps = captures(text, offset);
        if (!caps || !caps->get(0)) break;
        Match m0 = *caps->get(0);
        out.push_back(std::move(*caps));
        if (m0.end == m0.start) {
            if (m0.end >= text.size()) break;
            offset = advance_one_utf8_char(text, m0.end);
        } else {
            offset = m0.end;
        }
    }
    return out;
}

std::pair<std::string, std::size_t> Regex::replace_all_counted(
    std::string_view text, std::string_view replacement) const {
    auto all = captures_all(text);
    if (all.empty()) {
        return {std::string(text), 0};
    }
    std::string out;
    out.reserve(text.size());
    std::size_t last = 0;
    for (const auto& caps : all) {
        auto m0 = caps.get(0);
        if (!m0) continue;
        out.append(text.substr(last, m0->start - last));
        out.append(expand_replacement(replacement, caps));
        last = m0->end;
    }
    out.append(text.substr(last));
    return {std::move(out), all.size()};
}

std::string Regex::escape(std::string_view literal) {
    std::string out;
    out.reserve(literal.size() * 2);
    for (char c : literal) {
        switch (c) {
            case '\\': case '.': case '+': case '*': case '?':
            case '(': case ')': case '|': case '[': case ']':
            case '{': case '}': case '^': case '$': case '#':
            case '&': case '-': case '~':
                out.push_back('\\');
                out.push_back(c);
                break;
            default:
                out.push_back(c);
                break;
        }
    }
    return out;
}

std::string expand_replacement(std::string_view replacement, const Captures& caps) {
    std::string out;
    out.reserve(replacement.size());
    std::size_t i = 0;
    while (i < replacement.size()) {
        if (replacement[i] != '$') {
            out.push_back(replacement[i++]);
            continue;
        }
        if (i + 1 >= replacement.size()) {
            out.push_back('$');
            break;
        }
        char next = replacement[i + 1];
        if (next == '$') {
            out.push_back('$');
            i += 2;
            continue;
        }
        if (next == '{') {
            std::size_t close = replacement.find('}', i + 2);
            if (close == std::string_view::npos) {
                out.push_back('$');
                ++i;
                continue;
            }
            std::string_view token = replacement.substr(i + 2, close - (i + 2));
            bool all_digits = !token.empty();
            for (char ch : token) {
                if (ch < '0' || ch > '9') {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits) {
                std::size_t idx = std::stoull(std::string(token));
                if (auto m = caps.get(idx)) out.append(m->text);
            } else {
                if (auto m = caps.name(token)) out.append(m->text);
            }
            i = close + 1;
            continue;
        }
        if (is_ident_char(next)) {
            std::size_t end = i + 1;
            while (end < replacement.size() && is_ident_char(replacement[end])) {
                ++end;
            }
            std::string_view token = replacement.substr(i + 1, end - (i + 1));
            bool all_digits = true;
            for (char ch : token) {
                if (ch < '0' || ch > '9') {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits) {
                std::size_t idx = std::stoull(std::string(token));
                if (auto m = caps.get(idx)) out.append(m->text);
            } else {
                if (auto m = caps.name(token)) out.append(m->text);
            }
            i = end;
            continue;
        }
        out.push_back('$');
        ++i;
    }
    return out;
}

} // namespace marmel::regex

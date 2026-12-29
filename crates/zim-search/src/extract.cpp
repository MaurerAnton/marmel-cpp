// SPDX-License-Identifier: AGPL-3.0-only
// HTML-to-plain-text cleaner, entity decoder, title/heading/link/lead extractor,
// overlapping chunker, and query-centered snippet extractor.
// Rust origin: crates/zim-search/src/extract/mod.rs
#include "zim_search/zim_search.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace zim_search {

namespace {

std::string_view trim_view(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

char ascii_lower(char c) noexcept {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

std::string ascii_lower_string(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(ascii_lower(c));
    }
    return out;
}

bool starts_with_ci(std::string_view haystack, std::string_view needle) {
    if (needle.size() > haystack.size()) return false;
    for (size_t i = 0; i < needle.size(); ++i) {
        if (ascii_lower(haystack[i]) != ascii_lower(needle[i])) {
            return false;
        }
    }
    return true;
}

bool equals_ci(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) {
            return false;
        }
    }
    return true;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        if (cp >= 0xD800u && cp <= 0xDFFFu) {
            cp = 0xFFFDu;
        }
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        append_utf8(out, 0xFFFDu);
    }
}

bool is_block_break_tag(std::string_view tag) {
    return tag == "p" || tag == "div" || tag == "section" || tag == "article" ||
           tag == "header" || tag == "footer" || tag == "aside" || tag == "main" ||
           tag == "blockquote" || tag == "pre" || tag == "table" || tag == "ul" ||
           tag == "ol" || tag == "dl" || tag == "dt" || tag == "dd" || tag == "figure" ||
           tag == "figcaption" || tag == "form" || tag == "fieldset" || tag == "hr";
}

bool is_heading_tag(std::string_view tag) {
    return tag == "h1" || tag == "h2" || tag == "h3" ||
           tag == "h4" || tag == "h5" || tag == "h6";
}

bool is_inline_space_tag(std::string_view tag) {
    return tag == "td" || tag == "th" || tag == "img" || tag == "button" || tag == "input";
}

bool is_skip_container_tag(std::string_view tag) {
    return tag == "script" || tag == "style" || tag == "nav" || tag == "svg" ||
           tag == "template" || tag == "noscript";
}

/// Find closing tag `</tagname ...>` starting from `pos` (case-insensitive); returns
/// index right after '>' or npos if not found.
size_t find_closing_tag(std::string_view html, std::string_view tag_name, size_t pos) {
    const size_t n = html.size();
    while (pos + 2 < n) {
        size_t lt = html.find('<', pos);
        if (lt == std::string_view::npos) return std::string_view::npos;
        if (lt + 2 < n && html[lt + 1] == '/') {
            size_t p = lt + 2;
            while (p < n && std::isspace(static_cast<unsigned char>(html[p]))) ++p;
            if (p + tag_name.size() <= n &&
                equals_ci(html.substr(p, tag_name.size()), tag_name)) {
                size_t after = p + tag_name.size();
                if (after < n) {
                    char c = html[after];
                    if (std::isspace(static_cast<unsigned char>(c)) || c == '>' || c == '/') {
                        size_t gt = html.find('>', after);
                        if (gt != std::string_view::npos) {
                            return gt + 1;
                        }
                    }
                }
            }
        }
        pos = lt + 1;
    }
    return std::string_view::npos;
}

/// Parse tag name starting at `pos` (which points to '<'), returning lowercase tag name
/// and updating `pos` to point just past '>'. Returns empty string for comments/doctype.
std::string parse_tag_name_and_advance(std::string_view html, size_t& pos) {
    const size_t n = html.size();
    if (pos >= n || html[pos] != '<') {
        ++pos;
        return {};
    }
    // Skip comments <!-- ... -->
    if (pos + 3 < n && html[pos + 1] == '!' && html[pos + 2] == '-' && html[pos + 3] == '-') {
        size_t end = html.find("-->", pos + 4);
        pos = (end == std::string_view::npos) ? n : (end + 3);
        return {};
    }
    // Doctype or declaration
    if (pos + 1 < n && (html[pos + 1] == '!' || html[pos + 1] == '?')) {
        size_t gt = html.find('>', pos + 2);
        pos = (gt == std::string_view::npos) ? n : (gt + 1);
        return {};
    }
    size_t p = pos + 1;
    bool closing = false;
    if (p < n && html[p] == '/') {
        closing = true;
        ++p;
    }
    size_t start = p;
    while (p < n && (std::isalnum(static_cast<unsigned char>(html[p])) || html[p] == '-' || html[p] == ':')) {
        ++p;
    }
    std::string tag = ascii_lower_string(html.substr(start, p - start));
    // Find closing '>' respecting quotes
    char quote = 0;
    while (p < n) {
        char c = html[p];
        if (quote != 0) {
            if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '>') {
            ++p;
            break;
        }
        ++p;
    }
    pos = p;
    if (closing) {
        tag.insert(tag.begin(), '/');
    }
    return tag;
}

std::string strip_tags_to_text(std::string_view html) {
    std::string raw;
    raw.reserve(html.size());
    size_t i = 0;
    while (i < html.size()) {
        if (html[i] == '<') {
            size_t next = i;
            std::string tag = parse_tag_name_and_advance(html, next);
            if (!tag.empty() && tag[0] != '/') {
                std::string_view tv(tag);
                if (is_skip_container_tag(tv)) {
                    size_t end = find_closing_tag(html, tv, next);
                    i = (end == std::string_view::npos) ? html.size() : end;
                    continue;
                }
                if (is_block_break_tag(tv) || is_heading_tag(tv) || tv == "li" || tv == "tr" ||
                    tv == "br") {
                    raw.push_back(' ');
                }
            }
            i = next;
        } else {
            raw.push_back(html[i]);
            ++i;
        }
    }
    std::string decoded = decode_html_entities(raw);
    // Collapse whitespace
    std::string out;
    out.reserve(decoded.size());
    bool prev_space = true;
    for (unsigned char c : decoded) {
        if (std::isspace(c)) {
            if (!prev_space && !out.empty()) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            out.push_back(static_cast<char>(c));
            prev_space = false;
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

std::string normalize_lines(std::string_view text) {
    std::vector<std::string> lines;
    bool prev_empty = false;

    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
                                    ? text.substr(pos)
                                    : text.substr(pos, nl - pos);
        std::string clean_line;
        clean_line.reserve(line.size());
        bool prev_ws = true;
        for (char c : line) {
            if (c == '\r' || c == '\t' || c == '\v' || c == '\f') {
                c = ' ';
            }
            if (c == ' ') {
                if (!prev_ws && !clean_line.empty()) {
                    clean_line.push_back(' ');
                    prev_ws = true;
                }
            } else {
                clean_line.push_back(c);
                prev_ws = false;
            }
        }
        while (!clean_line.empty() && clean_line.back() == ' ') {
            clean_line.pop_back();
        }
        if (clean_line.empty()) {
            if (!prev_empty) {
                lines.push_back("");
                prev_empty = true;
            }
        } else {
            lines.push_back(std::move(clean_line));
            prev_empty = false;
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }

    // Trim leading and trailing blank lines
    while (!lines.empty() && lines.front().empty()) {
        lines.erase(lines.begin());
    }
    while (!lines.empty() && lines.back().empty()) {
        lines.pop_back();
    }

    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) out.push_back('\n');
        out.append(lines[i]);
    }
    return out;
}

size_t utf8_floor_boundary(std::string_view text, size_t idx) {
    size_t i = std::min(idx, text.size());
    while (i > 0 && (static_cast<unsigned char>(text[i]) & 0xC0u) == 0x80u) {
        --i;
    }
    return i;
}

size_t utf8_ceil_boundary(std::string_view text, size_t idx) {
    size_t i = std::min(idx, text.size());
    while (i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0u) == 0x80u) {
        ++i;
    }
    return i;
}

}  // namespace

std::string decode_html_entities(std::string_view input) {
    if (input.find('&') == std::string_view::npos) {
        return std::string(input);
    }

    std::string out;
    out.reserve(input.size());
    size_t i = 0;
    const size_t n = input.size();

    while (i < n) {
        if (input[i] != '&') {
            out.push_back(input[i]);
            ++i;
            continue;
        }
        size_t semi = input.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 16) {
            out.push_back('&');
            ++i;
            continue;
        }
        std::string_view ent = input.substr(i + 1, semi - i - 1);
        if (ent.empty()) {
            out.push_back('&');
            ++i;
            continue;
        }

        bool matched = true;
        if (ent.front() == '#') {
            uint32_t cp = 0;
            bool ok = false;
            if (ent.size() >= 2 && (ent[1] == 'x' || ent[1] == 'X')) {
                for (size_t k = 2; k < ent.size(); ++k) {
                    char c = ent[k];
                    if (c >= '0' && c <= '9') {
                        cp = cp * 16u + static_cast<uint32_t>(c - '0');
                        ok = true;
                    } else if (c >= 'a' && c <= 'f') {
                        cp = cp * 16u + static_cast<uint32_t>(c - 'a' + 10);
                        ok = true;
                    } else if (c >= 'A' && c <= 'F') {
                        cp = cp * 16u + static_cast<uint32_t>(c - 'A' + 10);
                        ok = true;
                    } else {
                        ok = false;
                        break;
                    }
                    if (cp > 0x10FFFFu) {
                        ok = false;
                        break;
                    }
                }
            } else {
                for (size_t k = 1; k < ent.size(); ++k) {
                    char c = ent[k];
                    if (c >= '0' && c <= '9') {
                        cp = cp * 10u + static_cast<uint32_t>(c - '0');
                        ok = true;
                    } else {
                        ok = false;
                        break;
                    }
                    if (cp > 0x10FFFFu) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok) {
                if (cp == 0 || cp == 0xA0u) {
                    out.push_back(' ');
                } else {
                    append_utf8(out, cp);
                }
                i = semi + 1;
                continue;
            }
            matched = false;
        } else if (ent == "amp" || ent == "AMP") {
            out.push_back('&');
        } else if (ent == "lt" || ent == "LT") {
            out.push_back('<');
        } else if (ent == "gt" || ent == "GT") {
            out.push_back('>');
        } else if (ent == "quot" || ent == "QUOT") {
            out.push_back('"');
        } else if (ent == "apos") {
            out.push_back('\'');
        } else if (ent == "nbsp") {
            out.push_back(' ');
        } else if (ent == "copy") {
            append_utf8(out, 0x00A9u);
        } else if (ent == "reg") {
            append_utf8(out, 0x00AEu);
        } else if (ent == "trade") {
            append_utf8(out, 0x2122u);
        } else if (ent == "mdash") {
            append_utf8(out, 0x2014u);
        } else if (ent == "ndash") {
            append_utf8(out, 0x2013u);
        } else if (ent == "hellip") {
            out.append("...");
        } else if (ent == "lsquo") {
            append_utf8(out, 0x2018u);
        } else if (ent == "rsquo") {
            append_utf8(out, 0x2019u);
        } else if (ent == "ldquo") {
            append_utf8(out, 0x201Cu);
        } else if (ent == "rdquo") {
            append_utf8(out, 0x201Du);
        } else if (ent == "bull") {
            append_utf8(out, 0x2022u);
        } else if (ent == "middot") {
            append_utf8(out, 0x00B7u);
        } else if (ent == "laquo") {
            append_utf8(out, 0x00ABu);
        } else if (ent == "raquo") {
            append_utf8(out, 0x00BBu);
        } else if (ent == "times") {
            append_utf8(out, 0x00D7u);
        } else if (ent == "divide") {
            append_utf8(out, 0x00F7u);
        } else if (ent == "deg") {
            append_utf8(out, 0x00B0u);
        } else if (ent == "plusmn") {
            append_utf8(out, 0x00B1u);
        } else if (ent == "euro") {
            append_utf8(out, 0x20ACu);
        } else if (ent == "pound") {
            append_utf8(out, 0x00A3u);
        } else if (ent == "yen") {
            append_utf8(out, 0x00A5u);
        } else if (ent == "sect") {
            append_utf8(out, 0x00A7u);
        } else if (ent == "para") {
            append_utf8(out, 0x00B6u);
        } else if (ent == "larr") {
            append_utf8(out, 0x2190u);
        } else if (ent == "rarr") {
            append_utf8(out, 0x2192u);
        } else if (ent == "uarr") {
            append_utf8(out, 0x2191u);
        } else if (ent == "darr") {
            append_utf8(out, 0x2193u);
        } else {
            matched = false;
        }

        if (matched) {
            i = semi + 1;
        } else {
            out.push_back('&');
            ++i;
        }
    }
    return out;
}

std::string clean_html(std::string_view raw_html) {
    // Fast path: plain text with no HTML tags
    if (raw_html.find('<') == std::string_view::npos) {
        return normalize_lines(raw_html);
    }

    // 1. Isolate the core document content container if standard semantic tags are present
    std::string_view content_slice = raw_html;
    static constexpr std::string_view kContainers[] = {
        "<div id=\"mw-content-text\"",
        "<div id=\"bodyContent\"",
        "<div id=\"content\"",
        "<main",
        "<article",
    };
    for (std::string_view marker : kContainers) {
        size_t pos = content_slice.find(marker);
        if (pos != std::string_view::npos) {
            content_slice = content_slice.substr(pos);
            break;
        }
    }

    // Cut off footer / navigation tail if present
    std::string_view trimmed_html = content_slice;
    static constexpr std::string_view kCutMarkers[] = {
        "<footer",
        "<div id=\"footer",
        "<div id=\"mw-navigation\"",
    };
    for (std::string_view marker : kCutMarkers) {
        size_t pos = trimmed_html.find(marker);
        if (pos != std::string_view::npos) {
            trimmed_html = trimmed_html.substr(0, pos);
            break;
        }
    }

    // Also strip <head>...</head> if a <body> element is present in the document
    if (raw_html.find("<body") != std::string_view::npos) {
        size_t head_start = 0;
        std::string_view scan = trimmed_html;
        size_t lt = scan.find("<head");
        if (lt != std::string_view::npos) {
            size_t after_tag = lt + 5;
            while (after_tag < scan.size() && std::isspace(static_cast<unsigned char>(scan[after_tag]))) {
                ++after_tag;
            }
            if (after_tag < scan.size() && (scan[after_tag] == '>' || scan[after_tag] == '/')) {
                size_t gt = scan.find('>', after_tag);
                if (gt != std::string_view::npos) {
                    size_t head_end = find_closing_tag(scan, "head", gt + 1);
                    if (head_end != std::string_view::npos) {
                        std::string rebuilt;
                        rebuilt.reserve(trimmed_html.size());
                        rebuilt.append(scan.substr(0, lt));
                        rebuilt.append(scan.substr(head_end));
                        head_start = 0;
                        (void)head_start;

                        // 2. Convert HTML tags to readable text
                        std::string buf;
                        buf.reserve(rebuilt.size());
                        size_t i = 0;
                        while (i < rebuilt.size()) {
                            if (rebuilt[i] == '<') {
                                size_t next = i;
                                std::string tag = parse_tag_name_and_advance(rebuilt, next);
                                if (!tag.empty()) {
                                    if (tag[0] == '/') {
                                        std::string_view tv(tag.data() + 1, tag.size() - 1);
                                        if (tv == "li") {
                                            buf.push_back('\n');
                                        } else if (is_block_break_tag(tv) || tv == "tr") {
                                            buf.append("\n\n");
                                        } else if (is_heading_tag(tv)) {
                                            buf.append("\n\n");
                                        }
                                    } else {
                                        std::string_view tv(tag);
                                        if (is_skip_container_tag(tv)) {
                                            size_t end = find_closing_tag(rebuilt, tv, next);
                                            i = (end == std::string_view::npos) ? rebuilt.size() : end;
                                            continue;
                                        }
                                        if (tv == "br" || tv == "hr") {
                                            buf.push_back('\n');
                                        } else if (tv == "li") {
                                            buf.append("\n- ");
                                        } else if (tv == "tr") {
                                            buf.push_back('\n');
                                        } else if (is_block_break_tag(tv)) {
                                            buf.append("\n\n");
                                        } else if (is_heading_tag(tv)) {
                                            buf.append("\n\n");
                                        } else if (is_inline_space_tag(tv)) {
                                            buf.push_back(' ');
                                        }
                                    }
                                }
                                i = next;
                            } else {
                                buf.push_back(rebuilt[i]);
                                ++i;
                            }
                        }
                        return normalize_lines(decode_html_entities(buf));
                    }
                }
            }
        }
    }

    // 2. Convert HTML tags to readable text
    std::string buf;
    buf.reserve(trimmed_html.size());
    size_t i = 0;
    while (i < trimmed_html.size()) {
        if (trimmed_html[i] == '<') {
            size_t next = i;
            std::string tag = parse_tag_name_and_advance(trimmed_html, next);
            if (!tag.empty()) {
                if (tag[0] == '/') {
                    std::string_view tv(tag.data() + 1, tag.size() - 1);
                    if (tv == "li") {
                        buf.push_back('\n');
                    } else if (is_block_break_tag(tv) || tv == "tr" || is_heading_tag(tv)) {
                        buf.append("\n\n");
                    }
                } else {
                    std::string_view tv(tag);
                    if (is_skip_container_tag(tv)) {
                        size_t end = find_closing_tag(trimmed_html, tv, next);
                        i = (end == std::string_view::npos) ? trimmed_html.size() : end;
                        continue;
                    }
                    if (tv == "br" || tv == "hr") {
                        buf.push_back('\n');
                    } else if (tv == "li") {
                        buf.append("\n- ");
                    } else if (tv == "tr") {
                        buf.push_back('\n');
                    } else if (is_block_break_tag(tv) || is_heading_tag(tv)) {
                        buf.append("\n\n");
                    } else if (is_inline_space_tag(tv)) {
                        buf.push_back(' ');
                    }
                }
            }
            i = next;
        } else {
            buf.push_back(trimmed_html[i]);
            ++i;
        }
    }

    // 3. Decode entities and normalize whitespace, removing repeated blank lines
    return normalize_lines(decode_html_entities(buf));
}

std::string extract_html_title(std::string_view raw_html) {
    // Try <title>...</title>
    {
        size_t pos = 0;
        while (pos < raw_html.size()) {
            size_t lt = raw_html.find('<', pos);
            if (lt == std::string_view::npos) break;
            size_t next = lt;
            std::string tag = parse_tag_name_and_advance(raw_html, next);
            if (tag == "title") {
                size_t end = find_closing_tag(raw_html, "title", next);
                if (end != std::string_view::npos) {
                    size_t close_lt = raw_html.rfind('<', end - 1);
                    std::string t = strip_tags_to_text(raw_html.substr(next, close_lt - next));
                    if (!t.empty()) return t;
                }
            }
            pos = next;
        }
    }
    // Try <h1>...</h1>, then <h2>...</h2>
    for (const char* htag : {"h1", "h2"}) {
        size_t pos = 0;
        while (pos < raw_html.size()) {
            size_t lt = raw_html.find('<', pos);
            if (lt == std::string_view::npos) break;
            size_t next = lt;
            std::string tag = parse_tag_name_and_advance(raw_html, next);
            if (tag == htag) {
                size_t end = find_closing_tag(raw_html, htag, next);
                if (end != std::string_view::npos) {
                    size_t close_lt = raw_html.rfind('<', end - 1);
                    std::string t = strip_tags_to_text(raw_html.substr(next, close_lt - next));
                    if (!t.empty()) return t;
                }
            }
            pos = next;
        }
    }
    return {};
}

std::vector<std::string> extract_headings(std::string_view raw_html) {
    std::vector<std::string> headings;
    size_t pos = 0;
    while (pos < raw_html.size()) {
        size_t lt = raw_html.find('<', pos);
        if (lt == std::string_view::npos) break;
        size_t next = lt;
        std::string tag = parse_tag_name_and_advance(raw_html, next);
        if (!tag.empty() && is_heading_tag(tag)) {
            size_t end = find_closing_tag(raw_html, tag, next);
            if (end != std::string_view::npos) {
                size_t close_lt = raw_html.rfind('<', end - 1);
                if (close_lt > next) {
                    std::string text = strip_tags_to_text(raw_html.substr(next, close_lt - next));
                    if (!text.empty()) {
                        headings.push_back(std::move(text));
                    }
                }
                pos = end;
                continue;
            }
        }
        pos = next;
    }
    return headings;
}

std::vector<std::string> extract_internal_links(std::string_view raw_html) {
    std::vector<std::string> links;
    size_t pos = 0;
    while (pos < raw_html.size()) {
        size_t lt = raw_html.find('<', pos);
        if (lt == std::string_view::npos) break;
        size_t gt = raw_html.find('>', lt + 1);
        if (gt == std::string_view::npos) break;
        std::string_view tag_src = raw_html.substr(lt, gt - lt + 1);
        // Check tag name is <a ...>
        size_t p = 1;
        while (p < tag_src.size() && std::isspace(static_cast<unsigned char>(tag_src[p]))) ++p;
        if (p + 1 < tag_src.size() && ascii_lower(tag_src[p]) == 'a' &&
            (std::isspace(static_cast<unsigned char>(tag_src[p + 1])) || tag_src[p + 1] == '>')) {
            // Scan attributes for href
            size_t ap = p + 1;
            while (ap < tag_src.size()) {
                while (ap < tag_src.size() && std::isspace(static_cast<unsigned char>(tag_src[ap]))) ++ap;
                size_t name_start = ap;
                while (ap < tag_src.size() && !std::isspace(static_cast<unsigned char>(tag_src[ap])) &&
                       tag_src[ap] != '=' && tag_src[ap] != '>') {
                    ++ap;
                }
                std::string_view attr_name = tag_src.substr(name_start, ap - name_start);
                while (ap < tag_src.size() && std::isspace(static_cast<unsigned char>(tag_src[ap]))) ++ap;
                if (ap < tag_src.size() && tag_src[ap] == '=') {
                    ++ap;
                    while (ap < tag_src.size() && std::isspace(static_cast<unsigned char>(tag_src[ap]))) ++ap;
                    std::string val;
                    if (ap < tag_src.size() && (tag_src[ap] == '"' || tag_src[ap] == '\'')) {
                        char q = tag_src[ap++];
                        size_t vstart = ap;
                        while (ap < tag_src.size() && tag_src[ap] != q) ++ap;
                        val = decode_html_entities(tag_src.substr(vstart, ap - vstart));
                        if (ap < tag_src.size()) ++ap;
                    } else {
                        size_t vstart = ap;
                        while (ap < tag_src.size() && !std::isspace(static_cast<unsigned char>(tag_src[ap])) &&
                               tag_src[ap] != '>') {
                            ++ap;
                        }
                        val = decode_html_entities(tag_src.substr(vstart, ap - vstart));
                    }
                    if (equals_ci(attr_name, "href")) {
                        std::string v = std::string(trim_view(val));
                        bool external = false;
                        std::string vl = ascii_lower_string(v);
                        if (vl.rfind("http://", 0) == 0 || vl.rfind("https://", 0) == 0 ||
                            vl.rfind("mailto:", 0) == 0 || vl.rfind("javascript:", 0) == 0 ||
                            vl.rfind("tel:", 0) == 0 || vl.rfind("data:", 0) == 0 ||
                            (!v.empty() && v.front() == '#') || v.empty()) {
                            external = true;
                        }
                        if (!external) {
                            while (v.size() >= 2 && v[0] == '.' && v[1] == '/') {
                                v.erase(0, 2);
                            }
                            if (!v.empty() && v.front() == '/') {
                                v.erase(0, 1);
                            }
                            size_t hash = v.find('#');
                            if (hash != std::string::npos) v.resize(hash);
                            if (!v.empty() &&
                                std::find(links.begin(), links.end(), v) == links.end()) {
                                links.push_back(std::move(v));
                            }
                        }
                    }
                }
            }
        }
        pos = gt + 1;
    }
    return links;
}

std::string extract_lead_paragraphs(std::string_view raw_html, size_t max_paragraphs) {
    if (max_paragraphs == 0) return {};
    std::vector<std::string> paras;
    size_t pos = 0;
    while (pos < raw_html.size() && paras.size() < max_paragraphs) {
        size_t lt = raw_html.find('<', pos);
        if (lt == std::string_view::npos) break;
        size_t next = lt;
        std::string tag = parse_tag_name_and_advance(raw_html, next);
        if (tag == "p") {
            size_t end = find_closing_tag(raw_html, "p", next);
            if (end != std::string_view::npos) {
                size_t close_lt = raw_html.rfind('<', end - 1);
                if (close_lt > next) {
                    std::string text = strip_tags_to_text(raw_html.substr(next, close_lt - next));
                    if (!text.empty()) {
                        paras.push_back(std::move(text));
                    }
                }
                pos = end;
                continue;
            }
        }
        pos = next;
    }
    if (paras.empty()) {
        std::string cleaned = clean_html(raw_html);
        size_t p = 0;
        while (p < cleaned.size() && paras.size() < max_paragraphs) {
            size_t nl = cleaned.find('\n', p);
            std::string_view line = (nl == std::string::npos)
                                        ? std::string_view(cleaned).substr(p)
                                        : std::string_view(cleaned).substr(p, nl - p);
            std::string_view trimmed = trim_view(line);
            if (!trimmed.empty()) {
                paras.emplace_back(trimmed);
            }
            if (nl == std::string::npos) break;
            p = nl + 1;
        }
    }

    std::string out;
    for (size_t i = 0; i < paras.size(); ++i) {
        if (i > 0) out.append("\n\n");
        out.append(paras[i]);
    }
    return out;
}

std::vector<DocumentChunk> chunk_text(
    uint32_t doc_id,
    std::string_view url,
    std::string_view title,
    std::string_view text,
    size_t target_words,
    size_t overlap_words,
    std::optional<size_t> max_chunks_per_doc,
    uint32_t& start_id) {
    if (max_chunks_per_doc && *max_chunks_per_doc == 0) {
        return {};
    }
    if (target_words == 0) {
        target_words = 1;
    }

    std::vector<std::string_view> words;
    size_t pos = 0;
    const size_t n = text.size();
    while (pos < n) {
        while (pos < n && std::isspace(static_cast<unsigned char>(text[pos]))) ++pos;
        if (pos >= n) break;
        size_t start = pos;
        while (pos < n && !std::isspace(static_cast<unsigned char>(text[pos]))) ++pos;
        words.push_back(text.substr(start, pos - start));
    }

    if (words.empty()) {
        return {};
    }

    auto join_words = [&](size_t start_idx, size_t end_idx) -> std::string {
        std::string joined;
        for (size_t i = start_idx; i < end_idx; ++i) {
            if (i > start_idx) joined.push_back(' ');
            joined.append(words[i]);
        }
        return joined;
    };

    if (words.size() <= target_words) {
        DocumentChunk c;
        c.id = start_id++;
        c.doc_id = doc_id;
        c.article_url = std::string(url);
        c.title = std::string(title);
        c.chunk_index = 0;
        c.text = join_words(0, words.size());
        return {std::move(c)};
    }

    std::vector<DocumentChunk> chunks;
    size_t start_idx = 0;
    uint32_t chunk_idx = 0;
    size_t step = (target_words > overlap_words) ? (target_words - overlap_words) : 1;

    while (start_idx < words.size()) {
        size_t end_idx = std::min(start_idx + target_words, words.size());
        DocumentChunk c;
        c.id = start_id++;
        c.doc_id = doc_id;
        c.article_url = std::string(url);
        c.title = std::string(title);
        c.chunk_index = chunk_idx;
        c.text = join_words(start_idx, end_idx);
        chunks.push_back(std::move(c));
        ++chunk_idx;

        if (max_chunks_per_doc && chunk_idx >= *max_chunks_per_doc) {
            break;
        }
        if (end_idx == words.size()) {
            break;
        }
        start_idx += step;
    }
    return chunks;
}

std::string extract_snippet(std::string_view text, std::string_view query, size_t max_chars) {
    std::vector<std::string> query_terms;
    size_t qpos = 0;
    while (qpos < query.size()) {
        while (qpos < query.size() && std::isspace(static_cast<unsigned char>(query[qpos]))) ++qpos;
        if (qpos >= query.size()) break;
        size_t start = qpos;
        while (qpos < query.size() && !std::isspace(static_cast<unsigned char>(query[qpos]))) ++qpos;
        std::string term;
        for (size_t i = start; i < qpos; ++i) {
            char c = query[i];
            // Keep ASCII alphanumerics and non-ASCII bytes, trim ASCII punctuation
            if (static_cast<unsigned char>(c) >= 0x80u ||
                std::isalnum(static_cast<unsigned char>(c))) {
                term.push_back(ascii_lower(c));
            }
        }
        if (!term.empty()) {
            query_terms.push_back(std::move(term));
        }
    }

    // Build byte-length-preserving lowercase view for ASCII while keeping UTF-8 bytes intact
    std::string text_lower;
    text_lower.reserve(text.size());
    for (char c : text) {
        text_lower.push_back(ascii_lower(c));
    }

    std::optional<size_t> best_pos;
    for (const auto& term : query_terms) {
        size_t found = text_lower.find(term);
        if (found != std::string::npos) {
            if (!best_pos || found < *best_pos) {
                best_pos = found;
            }
        }
    }

    size_t start_pos = best_pos.value_or(0);
    size_t half_window = max_chars / 2;

    size_t raw_start = utf8_floor_boundary(
        text, (start_pos > half_window) ? (start_pos - half_window) : 0);
    size_t window_start = raw_start;
    if (raw_start > 0) {
        std::string_view rest = text.substr(raw_start);
        size_t sp = rest.find(' ');
        if (sp != std::string_view::npos) {
            window_start = utf8_floor_boundary(text, raw_start + sp + 1);
        }
    }

    size_t target_end = utf8_ceil_boundary(text, window_start + max_chars);
    size_t window_end = text.size();
    if (target_end < text.size()) {
        std::string_view remaining = text.substr(window_start, target_end - window_start);
        size_t sp = remaining.rfind(' ');
        window_end = (sp != std::string_view::npos)
                         ? utf8_floor_boundary(text, window_start + sp)
                         : target_end;
    }

    std::string_view slice = text.substr(window_start, window_end - window_start);
    slice = trim_view(slice);

    std::string out;
    if (window_start > 0) out.append("...");
    out.append(slice);
    if (window_end < text.size()) out.append("...");
    return out;
}

}  // namespace zim_search

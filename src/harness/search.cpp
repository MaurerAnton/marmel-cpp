// SPDX-License-Identifier: AGPL-3.0-only
// Workspace search tools: gitignore-aware deterministic walker, PCRE2
// grep_search with unbalanced-delimiter auto-repair, and brace-expanding glob.
// Rust origin: src/harness/search.rs.

#include "marmel/harness/search.hpp"

#include <algorithm>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "marmel/harness/fs.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/regex_util.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"

namespace marmel::harness::search {

namespace {

constexpr std::string_view ORDERING_NOTE =
    "ordering: depth-first pre-order walk with sibling entries sorted lexicographically by path; "
    ".gitignore honored";

void append_footer(std::string& content, std::string_view footer) {
    if (content.empty()) {
        content.append(text_util::trim_start(footer));
    } else {
        content.append(footer);
    }
}

// ── UTF-8 codepoint helpers for brace expansion & glob translation ───────────

std::vector<std::string> split_utf8_chars(std::string_view s) {
    std::vector<std::string> out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        unsigned char b = static_cast<unsigned char>(s[i]);
        std::size_t len = 1;
        if (b < 0x80) len = 1;
        else if ((b & 0xE0) == 0xC0) len = 2;
        else if ((b & 0xF0) == 0xE0) len = 3;
        else if ((b & 0xF8) == 0xF0) len = 4;
        if (i + len > s.size()) len = 1;
        out.emplace_back(s.substr(i, len));
        i += len;
    }
    return out;
}

std::optional<std::size_t> find_open_brace(const std::vector<std::string>& chars) {
    std::size_t idx = 0;
    while (idx < chars.size()) {
        if (chars[idx] == "\\") {
            idx += 2;
            continue;
        }
        if (chars[idx] == "{") {
            return idx;
        }
        ++idx;
    }
    return std::nullopt;
}

std::optional<std::size_t> find_close_brace(const std::vector<std::string>& chars,
                                            std::size_t open) {
    std::size_t depth = 0;
    std::size_t idx = open + 1;
    while (idx < chars.size()) {
        if (chars[idx] == "\\") {
            idx += 2;
            continue;
        }
        if (chars[idx] == "{") {
            ++depth;
            ++idx;
        } else if (chars[idx] == "}") {
            if (depth == 0) return idx;
            --depth;
            ++idx;
        } else {
            ++idx;
        }
    }
    return std::nullopt;
}

std::vector<std::string> split_alternatives(const std::vector<std::string>& chars,
                                            std::size_t start,
                                            std::size_t end) {
    std::vector<std::string> parts;
    std::string current;
    std::size_t depth = 0;
    std::size_t idx = start;
    while (idx < end) {
        if (chars[idx] == "\\" && idx + 1 < end) {
            current.append(chars[idx]);
            current.append(chars[idx + 1]);
            idx += 2;
        } else if (chars[idx] == "{") {
            ++depth;
            current.push_back('{');
            ++idx;
        } else if (chars[idx] == "}") {
            if (depth > 0) --depth;
            current.push_back('}');
            ++idx;
        } else if (chars[idx] == "," && depth == 0) {
            parts.push_back(std::move(current));
            current.clear();
            ++idx;
        } else {
            current.append(chars[idx]);
            ++idx;
        }
    }
    parts.push_back(std::move(current));
    return parts;
}

bool expand_into(std::string_view current,
                 std::string_view original,
                 std::size_t depth,
                 std::vector<std::string>& out,
                 std::string* err_out) {
    auto chars = split_utf8_chars(current);
    auto open = find_open_brace(chars);
    if (!open.has_value()) {
        out.emplace_back(current);
        return true;
    }
    auto close = find_close_brace(chars, *open);
    if (!close.has_value()) {
        if (err_out) {
            *err_out = "malformed brace group: unbalanced '{' in '" + std::string(original) +
                       "' — every '{' needs a matching '}' (write '\\{' to match a literal brace)";
        }
        return false;
    }
    if (depth >= MAX_GLOB_BRACE_DEPTH) {
        if (err_out) {
            *err_out = "unsupported pattern '" + std::string(original) +
                       "': brace groups nested more than " + std::to_string(MAX_GLOB_BRACE_DEPTH) +
                       " levels deep";
        }
        return false;
    }
    if (*close == *open + 1) {
        if (err_out) {
            *err_out = "malformed brace group: empty '{}' in '" + std::string(original) + "'";
        }
        return false;
    }

    std::string prefix;
    for (std::size_t i = 0; i < *open; ++i) prefix.append(chars[i]);
    std::string tail;
    for (std::size_t i = *close + 1; i < chars.size(); ++i) tail.append(chars[i]);

    auto alts = split_alternatives(chars, *open + 1, *close);
    for (const auto& alt : alts) {
        std::string combined;
        combined.reserve(prefix.size() + alt.size() + tail.size());
        combined.append(prefix);
        combined.append(alt);
        combined.append(tail);
        if (!expand_into(combined, original, depth + 1, out, err_out)) {
            return false;
        }
        if (out.size() > MAX_GLOB_ALTERNATIVES) {
            if (err_out) {
                *err_out = "unsupported pattern '" + std::string(original) +
                           "': brace expansion produces more than " +
                           std::to_string(MAX_GLOB_ALTERNATIVES) + " alternatives";
            }
            return false;
        }
    }
    return true;
}

std::optional<regex::Regex> glob_to_regex(std::string_view pattern, std::string* err_out) {
    std::string re = "^";
    auto chars = split_utf8_chars(pattern);
    for (std::size_t i = 0; i < chars.size(); ++i) {
        const std::string& c = chars[i];
        if (c == "\\") {
            if (i + 1 < chars.size()) {
                re.append(regex::Regex::escape(chars[++i]));
            } else {
                re.append("\\\\");
            }
        } else if (c == "*") {
            if (i + 1 < chars.size() && chars[i + 1] == "*") {
                ++i;
                if (i + 1 < chars.size() && chars[i + 1] == "/") {
                    ++i;
                    re.append("(?:.*/)?");
                } else {
                    re.append(".*");
                }
            } else {
                re.append("[^/]*");
            }
        } else if (c == "?") {
            re.append("[^/]");
        } else if (c == ".") {
            re.append("\\.");
        } else if (c == "/") {
            re.push_back('/');
        } else {
            re.append(regex::Regex::escape(c));
        }
    }
    re.push_back('$');
    std::string compile_err;
    auto compiled = regex::Regex::compile(re, &compile_err);
    if (!compiled.has_value() && err_out) {
        *err_out = "pattern compiles to an invalid matcher: " + compile_err;
    }
    return compiled;
}

// ── Unbalanced delimiter repair for grep_search regexes ──────────────────────

std::string repair_unbalanced_regex(std::string_view pattern) {
    auto chars = split_utf8_chars(pattern);
    std::vector<std::size_t> open_parens;
    std::vector<std::size_t> open_brackets;
    std::unordered_set<std::size_t> unmatched;

    std::size_t i = 0;
    while (i < chars.size()) {
        if (chars[i] == "\\") {
            i += 2;
            continue;
        }
        if (chars[i] == "(") {
            open_parens.push_back(i);
        } else if (chars[i] == ")") {
            if (open_parens.empty()) unmatched.insert(i);
            else open_parens.pop_back();
        } else if (chars[i] == "[") {
            open_brackets.push_back(i);
        } else if (chars[i] == "]") {
            if (open_brackets.empty()) unmatched.insert(i);
            else open_brackets.pop_back();
        }
        ++i;
    }
    for (std::size_t idx : open_parens) unmatched.insert(idx);
    for (std::size_t idx : open_brackets) unmatched.insert(idx);

    if (unmatched.empty()) {
        return std::string(pattern);
    }
    std::string out;
    out.reserve(pattern.size() + unmatched.size());
    for (std::size_t idx = 0; idx < chars.size(); ++idx) {
        if (unmatched.count(idx) > 0) out.push_back('\\');
        out.append(chars[idx]);
    }
    return out;
}

std::optional<regex::Regex> compile_grep_regex(std::string_view pattern, std::string* err_out) {
    std::string orig_err;
    if (auto re = regex::Regex::compile(pattern, &orig_err); re.has_value()) {
        return re;
    }
    std::string repaired = repair_unbalanced_regex(pattern);
    if (repaired != pattern) {
        if (auto re = regex::Regex::compile(repaired, nullptr); re.has_value()) {
            return re;
        }
    }
    if (err_out) *err_out = orig_err;
    return std::nullopt;
}

// ── Gitignore-aware deterministic depth-first sorted directory walker ────────

struct IgnoreRule {
    std::filesystem::path base_dir;
    bool negated = false;
    bool dir_only = false;
    bool anchored = false;
    regex::Regex matcher;
};

std::string gitignore_glob_to_regex(std::string_view pat, bool anchored) {
    std::string re = anchored ? "^" : "(?:^|/)";
    std::size_t i = 0;
    while (i < pat.size()) {
        char c = pat[i];
        if (c == '\\' && i + 1 < pat.size()) {
            re.append(regex::Regex::escape(pat.substr(i + 1, 1)));
            i += 2;
        } else if (c == '*') {
            if (i + 1 < pat.size() && pat[i + 1] == '*') {
                i += 2;
                if (i < pat.size() && pat[i] == '/') {
                    ++i;
                    re.append("(?:.*/)?");
                } else {
                    re.append(".*");
                }
            } else {
                re.append("[^/]*");
                ++i;
            }
        } else if (c == '?') {
            re.append("[^/]");
            ++i;
        } else if (c == '[') {
            std::size_t close = pat.find(']', i + 1);
            if (close != std::string_view::npos) {
                std::string cls(pat.substr(i, close - i + 1));
                if (cls.size() >= 2 && cls[1] == '!') cls[1] = '^';
                re.append(cls);
                i = close + 1;
            } else {
                re.append("\\[");
                ++i;
            }
        } else {
            re.append(regex::Regex::escape(pat.substr(i, 1)));
            ++i;
        }
    }
    re.push_back('$');
    return re;
}

void load_ignore_file(const std::filesystem::path& file_path,
                      const std::filesystem::path& base_dir,
                      std::vector<IgnoreRule>& rules) {
    std::ifstream ifs(file_path);
    if (!ifs) return;

    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // Strip unescaped trailing spaces
        while (!line.empty() && line.back() == ' ') {
            if (line.size() >= 2 && line[line.size() - 2] == '\\') {
                line.erase(line.size() - 2, 1);
                break;
            }
            line.pop_back();
        }
        if (line.empty() || line[0] == '#') continue;

        bool negated = false;
        std::size_t pos = 0;
        if (line[0] == '!') {
            negated = true;
            pos = 1;
        } else if (line.size() >= 2 && line[0] == '\\' && (line[1] == '#' || line[1] == '!')) {
            pos = 1;
        }

        std::string_view pat(line);
        pat.remove_prefix(pos);
        if (pat.empty()) continue;

        bool dir_only = false;
        if (pat.back() == '/') {
            dir_only = true;
            pat.remove_suffix(1);
        }
        if (pat.empty()) continue;

        bool anchored = false;
        if (pat.front() == '/') {
            anchored = true;
            pat.remove_prefix(1);
        } else if (pat.find('/') != std::string_view::npos) {
            anchored = true;
        }
        if (pat.empty()) continue;

        std::string re_str = gitignore_glob_to_regex(pat, anchored);
        auto compiled = regex::Regex::compile(re_str);
        if (compiled.has_value()) {
            rules.push_back(IgnoreRule{base_dir, negated, dir_only, anchored, std::move(*compiled)});
        }
    }
}

bool is_ignored(const std::filesystem::path& path,
                bool is_dir,
                const std::vector<IgnoreRule>& rules) {
    bool ignored = false;
    for (const auto& rule : rules) {
        if (rule.dir_only && !is_dir) continue;
        std::error_code ec;
        std::filesystem::path rel = std::filesystem::relative(path, rule.base_dir, ec);
        if (ec) continue;
        std::string rel_str = rel.generic_string();
        if (rel_str.empty() || rel_str == "." ||
            (rel_str.size() >= 2 && rel_str[0] == '.' && rel_str[1] == '.')) {
            continue;
        }
        if (rule.matcher.is_match(rel_str)) {
            ignored = !rule.negated;
        }
    }
    return ignored;
}

void walk_dir_sorted(const std::filesystem::path& dir,
                     const std::filesystem::path& walk_root,
                     std::vector<IgnoreRule>& rules,
                     const std::function<void(const std::filesystem::path&)>& on_file) {
    const std::size_t saved_rules = rules.size();
    std::error_code ec;
    for (const char* name : {".gitignore", ".ignore"}) {
        std::filesystem::path ig = dir / name;
        if (std::filesystem::is_regular_file(ig, ec)) {
            load_ignore_file(ig, dir, rules);
        }
    }

    std::vector<std::filesystem::directory_entry> entries;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        entries.push_back(entry);
    }
    std::sort(entries.begin(), entries.end(),
              [](const std::filesystem::directory_entry& a,
                 const std::filesystem::directory_entry& b) {
                  return a.path().string() < b.path().string();
              });

    for (const auto& entry : entries) {
        const std::filesystem::path& p = entry.path();
        const std::string fname = p.filename().string();
        // Skip hidden dotfiles/directories (matches ignore::WalkBuilder default hidden(true))
        if (!fname.empty() && fname[0] == '.') {
            continue;
        }
        std::error_code st_ec;
        const bool is_symlink = entry.is_symlink(st_ec);
        if (is_symlink) continue; // WalkBuilder defaults follow_links(false)
        const bool is_dir = entry.is_directory(st_ec);
        const bool is_file = entry.is_regular_file(st_ec);
        if (!is_dir && !is_file) continue;

        if (is_ignored(p, is_dir, rules)) {
            continue;
        }
        if (is_dir) {
            walk_dir_sorted(p, walk_root, rules, on_file);
        } else {
            on_file(p);
        }
    }

    rules.erase(rules.begin() + static_cast<std::ptrdiff_t>(saved_rules), rules.end());
}

void walk_files(const std::filesystem::path& root,
                const std::function<void(const std::filesystem::path&)>& on_file) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(root, ec)) {
        on_file(root);
        return;
    }
    if (!std::filesystem::is_directory(root, ec)) {
        return;
    }

    std::vector<IgnoreRule> rules;
    // Load ancestor .gitignore files up to workspace root / git root
    std::vector<std::filesystem::path> ancestors;
    std::filesystem::path cur = root.parent_path();
    while (!cur.empty() && cur != cur.parent_path()) {
        ancestors.push_back(cur);
        if (std::filesystem::exists(cur / ".git", ec)) {
            break;
        }
        cur = cur.parent_path();
    }
    std::reverse(ancestors.begin(), ancestors.end());
    for (const auto& anc : ancestors) {
        if (std::filesystem::is_regular_file(anc / ".gitignore", ec)) {
            load_ignore_file(anc / ".gitignore", anc, rules);
        }
        if (std::filesystem::is_regular_file(anc / ".git" / "info" / "exclude", ec)) {
            load_ignore_file(anc / ".git" / "info" / "exclude", anc, rules);
        }
    }
    if (std::filesystem::is_regular_file(root / ".git" / "info" / "exclude", ec)) {
        load_ignore_file(root / ".git" / "info" / "exclude", root, rules);
    }

    walk_dir_sorted(root, root, rules, on_file);
}

std::string grep_truncation_footer(std::size_t returned,
                                   std::size_t total_matches,
                                   std::size_t requested,
                                   std::size_t applied) {
    const std::size_t hidden = total_matches - returned;
    std::ostringstream oss;
    oss << "\n\n" << GREP_TRUNCATION_MARKER << " truncated: true\n"
        << "returned_matches: " << returned << "\n"
        << "total_matches: " << total_matches << "\n"
        << "hidden_matches: " << hidden << "\n"
        << "max_results: " << applied << "\n";
    if (requested > applied) {
        oss << "max_results_requested: " << requested << " clamped_to: " << GREP_HARD_CAP << "\n";
    }
    oss << ORDERING_NOTE << "\n"
        << "hint: the list above is NOT complete — " << hidden
        << " more match(es) exist. Narrow the search with a more specific `pattern` or a narrower "
           "`path`, or raise `max_results` (max "
        << GREP_HARD_CAP << ").";
    return oss.str();
}

std::string glob_truncation_footer(std::size_t returned,
                                   std::size_t total_matches,
                                   std::size_t requested,
                                   std::size_t applied,
                                   std::size_t alternatives) {
    const std::size_t hidden = total_matches - returned;
    std::ostringstream oss;
    oss << "\n\n" << GLOB_TRUNCATION_MARKER << " truncated: true\n"
        << "returned_paths: " << returned << "\n"
        << "total_matches: " << total_matches << "\n"
        << "hidden_matches: " << hidden << "\n"
        << "max_results: " << applied << "\n"
        << "pattern_alternatives: " << alternatives << "\n";
    if (requested > applied) {
        oss << "max_results_requested: " << requested << " clamped_to: " << GLOB_HARD_CAP << "\n";
    }
    oss << ORDERING_NOTE << "; returned paths are the lexicographically first " << applied << " of "
        << total_matches << "\n"
        << "hint: the list above is NOT complete — " << hidden
        << " more match(es) exist. Narrow the pattern (add a directory prefix, or pin the "
           "extension with a brace group such as `*.rs`), or raise `max_results` (max "
        << GLOB_HARD_CAP << ").";
    return oss.str();
}

} // namespace

std::optional<std::vector<std::string>> expand_braces(std::string_view pattern,
                                                      std::string* err_out) {
    std::vector<std::string> out;
    if (!expand_into(pattern, pattern, 0, out, err_out)) {
        return std::nullopt;
    }
    std::set<std::string> seen;
    std::vector<std::string> dedup;
    dedup.reserve(out.size());
    for (auto& alt : out) {
        if (seen.insert(alt).second) {
            dedup.push_back(std::move(alt));
        }
    }
    return dedup;
}

bool glob_match(std::string_view pattern, std::string_view path) {
    auto alts = expand_braces(pattern);
    if (!alts.has_value()) return false;
    std::string norm(path);
    while (norm.size() >= 2 && norm[0] == '.' && norm[1] == '/') {
        norm.erase(0, 2);
    }
    for (const auto& alt : *alts) {
        auto re = glob_to_regex(alt, nullptr);
        if (re.has_value() && re->is_match(norm)) {
            return true;
        }
    }
    return false;
}

DispatchOutcome grep_search(const Json& args) {
    ToolError err;
    auto pat_sv = fs::str_arg(args, "pattern", tool_names::TOOL_GREP_SEARCH, &err);
    if (!pat_sv.has_value()) return {std::nullopt, std::move(err)};

    std::string_view raw_root = ".";
    if (const Json* p = args.get("path"); p && p->is_string()) {
        raw_root = p->as_string();
    }
    auto safe_root = fs::resolve_safe_path(raw_root, tool_names::TOOL_GREP_SEARCH, &err);
    if (!safe_root.has_value()) return {std::nullopt, std::move(err)};

    auto requested_opt = fs::usize_arg(args, "max_results", 100, tool_names::TOOL_GREP_SEARCH, &err);
    if (!requested_opt.has_value()) return {std::nullopt, std::move(err)};
    const std::size_t requested = *requested_opt;
    const std::size_t max_results = std::min(requested, GREP_HARD_CAP);

    std::string re_err;
    auto re = compile_grep_regex(*pat_sv, &re_err);
    if (!re.has_value()) {
        return {std::nullopt,
                ToolError::bad_arguments(std::string(tool_names::TOOL_GREP_SEARCH),
                                         "invalid regex: " + re_err)};
    }

    std::vector<std::string> results;
    std::size_t total_matches = 0;

    walk_files(*safe_root, [&](const std::filesystem::path& file_path) {
        std::ifstream ifs(file_path, std::ios::binary);
        if (!ifs) return;
        std::string content((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
        // Skip binary files containing NUL bytes
        if (content.find('\0') != std::string::npos) return;

        std::size_t line_no = 0;
        std::size_t pos = 0;
        while (pos <= content.size()) {
            std::size_t nl = content.find('\n', pos);
            std::size_t len = (nl == std::string::npos) ? (content.size() - pos) : (nl - pos);
            if (nl == std::string::npos && len == 0 && pos == content.size()) break;
            std::string_view line(content.data() + pos, len);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            ++line_no;
            if (re->is_match(line)) {
                ++total_matches;
                if (results.size() < max_results) {
                    results.push_back(file_path.string() + ":" + std::to_string(line_no) + ": " +
                                      std::string(line));
                }
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
    });

    if (total_matches == 0) {
        return {ToolResult::ok("no matches"), std::nullopt};
    }

    std::string out;
    for (std::size_t i = 0; i < results.size(); ++i) {
        if (i > 0) out.push_back('\n');
        out.append(results[i]);
    }
    if (total_matches > results.size()) {
        append_footer(out, grep_truncation_footer(results.size(), total_matches, requested,
                                                  max_results));
    }
    return {ToolResult::ok(std::move(out)), std::nullopt};
}

DispatchOutcome glob(const Json& args) {
    ToolError err;
    auto pat_sv = fs::str_arg(args, "pattern", tool_names::TOOL_GLOB, &err);
    if (!pat_sv.has_value()) return {std::nullopt, std::move(err)};

    auto requested_opt =
        fs::usize_arg(args, "max_results", GLOB_HARD_CAP, tool_names::TOOL_GLOB, &err);
    if (!requested_opt.has_value()) return {std::nullopt, std::move(err)};
    const std::size_t requested = *requested_opt;
    const std::size_t max_results = std::min(requested, GLOB_HARD_CAP);

    std::string brace_err;
    auto alts = expand_braces(*pat_sv, &brace_err);
    if (!alts.has_value()) {
        return {std::nullopt,
                ToolError::bad_arguments(std::string(tool_names::TOOL_GLOB), brace_err)};
    }

    std::vector<regex::Regex> regexes;
    regexes.reserve(alts->size());
    for (const auto& alt : *alts) {
        std::string re_err;
        auto re = glob_to_regex(alt, &re_err);
        if (!re.has_value()) {
            return {std::nullopt,
                    ToolError::bad_arguments(std::string(tool_names::TOOL_GLOB),
                                             "invalid glob pattern '" + alt + "': " + re_err)};
        }
        regexes.push_back(std::move(*re));
    }

    const std::filesystem::path root = get_workspace_root();
    std::set<std::string> matched;
    std::size_t total_matches = 0;

    walk_files(root, [&](const std::filesystem::path& file_path) {
        std::error_code ec;
        std::filesystem::path rel_p = std::filesystem::relative(file_path, root, ec);
        std::string rel = ec ? file_path.generic_string() : rel_p.generic_string();
        while (rel.size() >= 2 && rel[0] == '.' && rel[1] == '/') {
            rel.erase(0, 2);
        }
        bool any = false;
        for (const auto& re : regexes) {
            if (re.is_match(rel)) {
                any = true;
                break;
            }
        }
        if (any) {
            ++total_matches;
            matched.insert(std::move(rel));
            if (matched.size() > max_results) {
                auto last = matched.end();
                --last;
                matched.erase(last);
            }
        }
    });

    if (total_matches == 0) {
        return {ToolResult::ok("no matches"), std::nullopt};
    }

    std::string out;
    bool first = true;
    for (const auto& m : matched) {
        if (!first) out.push_back('\n');
        first = false;
        out.append(m);
    }
    if (total_matches > matched.size()) {
        append_footer(out, glob_truncation_footer(matched.size(), total_matches, requested,
                                                  max_results, alts->size()));
    }
    return {ToolResult::ok(std::move(out)), std::nullopt};
}

} // namespace marmel::harness::search

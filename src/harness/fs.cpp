// SPDX-License-Identifier: AGPL-3.0-only
// Workspace-confined filesystem tools: read_file (262144-byte cap + structured
// truncation report), write_file (atomic O_EXCL + rename), replace (exact +
// PCRE2 regex with expected_matches & 64-shard per-path locking), and
// cross-platform path normalization & containment.
// Rust origin: src/harness/fs.rs.

#include "marmel/harness/fs.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>

#include "marmel/agents/catalog.hpp"
#include "marmel/async_util.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/regex_util.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"

namespace marmel::harness::fs {

namespace {

constexpr std::size_t REPLACE_LOCK_SHARDS = 64;
constexpr std::size_t STAGING_CREATE_ATTEMPTS = 64;
constexpr std::size_t STAGING_NAME_MAX_STEM = 48;

std::array<std::mutex, REPLACE_LOCK_SHARDS> g_replace_locks;
std::atomic<std::uint64_t> g_staging_seq{0};

constexpr std::array<std::string_view, 10> WINDOWS_PATH_PREFIXES = {
    R"(\\?\UNC\)",
    R"(\\?\GLOBALROOT\)",
    R"(\\?\)",
    R"(\\.\)",
    R"(\\localhost\)",
    "//?/UNC/",
    "//?/GLOBALROOT/",
    "//?/",
    "//./",
    "//localhost/",
};

std::string containment_key_in_family(std::string_view raw, PathFamily family) {
    if (family == PathFamily::Unix) {
        return std::string(raw);
    }
    std::string key = normalize_for_compare_in_family(raw, family);
    if (key.size() >= 2 && key[1] == ':') {
        if (key[0] >= 'a' && key[0] <= 'z') {
            key[0] = static_cast<char>(key[0] - 'a' + 'A');
        }
        for (std::size_t i = 2; i < key.size(); ++i) {
            if (key[i] >= 'A' && key[i] <= 'Z') {
                key[i] = static_cast<char>(key[i] - 'A' + 'a');
            }
        }
    } else {
        for (char& ch : key) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
        }
    }
    return key;
}

std::vector<std::string_view> key_components(std::string_view key) {
    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    while (pos <= key.size()) {
        std::size_t slash = key.find('/', pos);
        std::string_view part = (slash == std::string_view::npos)
                                    ? key.substr(pos)
                                    : key.substr(pos, slash - pos);
        if (!part.empty() && part != ".") {
            parts.push_back(part);
        }
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    return parts;
}

std::size_t fnv1a_hash(std::string_view s) noexcept {
    std::uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned char b : s) {
        h ^= b;
        h *= 0x100000001b3ULL;
    }
    return static_cast<std::size_t>(h);
}

std::unique_lock<std::mutex> lock_path_shard(const std::filesystem::path& path) {
    const std::string key = containment_key_in_family(path.string(), current_path_family());
    const std::size_t shard = fnv1a_hash(key) % REPLACE_LOCK_SHARDS;
    return std::unique_lock<std::mutex>(g_replace_locks[shard]);
}

bool is_anchor_component(const std::string& part) {
    if (part == "/" || part == "\\" || part == ".") return true;
    return !part.empty() && part.back() == ':';
}

std::filesystem::path join_normalized(const std::filesystem::path& anchor,
                                      const std::vector<std::filesystem::path>& tail) {
    std::vector<std::string> parts;
    for (const auto& c : anchor) {
        parts.push_back(c.string());
    }
    for (const auto& c : tail) {
        std::string s = c.string();
        if (s.empty() || s == ".") {
            continue;
        }
        if (s == "..") {
            if (!parts.empty() && !is_anchor_component(parts.back())) {
                parts.pop_back();
            }
        } else {
            parts.push_back(std::move(s));
        }
    }
    std::filesystem::path out;
    for (const auto& p : parts) {
        out /= p;
    }
    return out;
}

std::optional<std::filesystem::path> canonical_existing_prefix(const std::filesystem::path& path) {
    std::vector<std::filesystem::path> comps;
    for (const auto& c : path) {
        comps.push_back(c);
    }
    for (std::size_t split = comps.size(); split > 0; --split) {
        if (split < comps.size()) {
            const std::string next_s = comps[split].string();
            if (next_s == "/" || next_s == "\\") {
                continue;
            }
        }
        std::filesystem::path anchor;
        for (std::size_t i = 0; i < split; ++i) {
            anchor /= comps[i];
        }
        std::error_code ec;
        std::filesystem::path canonical = std::filesystem::canonical(anchor, ec);
        if (!ec) {
            std::vector<std::filesystem::path> tail(comps.begin() + static_cast<std::ptrdiff_t>(split),
                                                    comps.end());
            return join_normalized(canonical, tail);
        }
    }
    return std::nullopt;
}

ToolError escape_denied(std::string_view raw_path, std::string_view tool_name) {
    return ToolError::forbidden(std::string(tool_name),
                                "access denied: path '" + std::string(raw_path) +
                                    "' escapes workspace root");
}

std::size_t utf8_seq_len(unsigned char lead) noexcept {
    if (lead < 0x80) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

void drop_partial_utf8_tail(std::string& bytes) {
    const std::size_t scan = std::min<std::size_t>(bytes.size(), 4);
    for (std::size_t back = 1; back <= scan; ++back) {
        unsigned char lead = static_cast<unsigned char>(bytes[bytes.size() - back]);
        if ((lead & 0xC0) == 0x80) {
            continue;
        }
        if (utf8_seq_len(lead) > back) {
            bytes.resize(bytes.size() - back);
        }
        return;
    }
    if (bytes.size() >= 4) {
        bytes.resize(bytes.size() - 4);
    } else {
        bytes.clear();
    }
}

std::string utf8_lossy(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    std::size_t i = 0;
    while (i < raw.size()) {
        unsigned char b0 = static_cast<unsigned char>(raw[i]);
        if (b0 < 0x80) {
            out.push_back(static_cast<char>(b0));
            ++i;
            continue;
        }
        std::size_t len = utf8_seq_len(b0);
        bool valid = (len > 1 && i + len <= raw.size());
        if (valid) {
            for (std::size_t k = 1; k < len; ++k) {
                if ((static_cast<unsigned char>(raw[i + k]) & 0xC0) != 0x80) {
                    valid = false;
                    break;
                }
            }
            if (valid) {
                std::uint32_t cp = 0;
                if (len == 2) {
                    cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(raw[i + 1]) & 0x3Fu);
                    if (cp < 0x80) valid = false;
                } else if (len == 3) {
                    cp = ((b0 & 0x0Fu) << 12) |
                         ((static_cast<unsigned char>(raw[i + 1]) & 0x3Fu) << 6) |
                         (static_cast<unsigned char>(raw[i + 2]) & 0x3Fu);
                    if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) valid = false;
                } else if (len == 4) {
                    cp = ((b0 & 0x07u) << 18) |
                         ((static_cast<unsigned char>(raw[i + 1]) & 0x3Fu) << 12) |
                         ((static_cast<unsigned char>(raw[i + 2]) & 0x3Fu) << 6) |
                         (static_cast<unsigned char>(raw[i + 3]) & 0x3Fu);
                    if (cp < 0x10000 || cp > 0x10FFFF) valid = false;
                }
            }
        }
        if (valid) {
            out.append(raw.substr(i, len));
            i += len;
        } else {
            out.append("\xEF\xBF\xBD"); // U+FFFD
            ++i;
        }
    }
    return out;
}

std::string slice_utf8_chars(std::string_view utf8,
                             std::size_t start_char,
                             std::size_t end_char,
                             std::size_t& total_chars_out) {
    total_chars_out = 0;
    std::size_t byte_start = utf8.size();
    std::size_t byte_end = utf8.size();
    std::size_t i = 0;
    while (i < utf8.size()) {
        if (total_chars_out == start_char) {
            byte_start = i;
        }
        if (total_chars_out == end_char) {
            byte_end = i;
        }
        unsigned char b = static_cast<unsigned char>(utf8[i]);
        std::size_t step = utf8_seq_len(b);
        if (i + step > utf8.size()) step = 1;
        i += step;
        ++total_chars_out;
    }
    if (total_chars_out <= start_char) {
        return {};
    }
    if (end_char >= total_chars_out) {
        byte_end = utf8.size();
    }
    if (byte_start >= byte_end) {
        return {};
    }
    return std::string(utf8.substr(byte_start, byte_end - byte_start));
}

std::string read_truncation_footer(std::uint64_t file_bytes,
                                   std::size_t bytes_read,
                                   std::size_t window_chars,
                                   std::size_t start,
                                   std::size_t end,
                                   std::size_t offset,
                                   std::size_t limit) {
    std::ostringstream oss;
    oss << "\n\n" << READ_FILE_TRUNCATION_MARKER << " truncated: true\n"
        << "reason: file_bytes=" << file_bytes << " exceeds read_cap_bytes=" << READ_FILE_MAX_BYTES << "\n"
        << "file_bytes: " << file_bytes << "\n"
        << "read_cap_bytes: " << READ_FILE_MAX_BYTES << "\n"
        << "bytes_read: " << bytes_read << "\n"
        << "loaded_characters: " << window_chars << "\n"
        << "showing_characters: " << start << "-" << end << "\n";
    if (offset >= window_chars) {
        oss << "requested_offset_beyond_loaded_head: true\n"
            << "hint: offset " << offset << " is past the " << window_chars
            << " characters that fit inside the read cap; re-run with a smaller offset (max "
            << window_chars << ") and limit=" << limit
            << ", or use grep_search/glob to locate the section.";
    } else {
        oss << "next_offset: " << end << "\n"
            << "hint: re-run with offset=" << end << " limit=" << limit
            << " to continue inside the loaded head; bytes past " << bytes_read
            << " were never read, so use grep_search/glob to reach sections further in.";
    }
    return oss.str();
}

std::string staging_stem(const std::filesystem::path& target) {
    std::string raw = target.filename().string();
    std::string clipped(text_util::truncate_chars(raw, STAGING_NAME_MAX_STEM));
    for (char& c : clipped) {
        if (c == '/' || c == '\\' || c == '\0') {
            c = '_';
        }
    }
    return clipped;
}

class StagedTempGuard {
public:
    explicit StagedTempGuard(std::filesystem::path path) : path_(std::move(path)), armed_(true) {}
    ~StagedTempGuard() {
        if (armed_) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
    }
    void commit() noexcept { armed_ = false; }

private:
    std::filesystem::path path_;
    bool armed_ = false;
};

} // namespace

std::string_view strip_windows_path_prefix(std::string_view raw) noexcept {
    for (std::string_view prefix : WINDOWS_PATH_PREFIXES) {
        if (raw.size() >= prefix.size() &&
            text_util::eq_ignore_ascii_case(raw.substr(0, prefix.size()), prefix)) {
            return raw.substr(prefix.size());
        }
    }
    return raw;
}

std::string normalize_for_compare_in_family(std::string_view raw, PathFamily family) {
    if (family == PathFamily::Unix) {
        return std::string(raw);
    }
    std::string out(strip_windows_path_prefix(raw));
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

std::string normalize_for_compare(std::string_view raw) {
    return normalize_for_compare_in_family(raw, current_path_family());
}

std::filesystem::path map_path(std::string_view path) {
    const std::filesystem::path cur_dir = get_workspace_root();
    if (path.size() >= WORKSPACE_PREFIX.size() &&
        path.substr(0, WORKSPACE_PREFIX.size()) == WORKSPACE_PREFIX) {
        std::string_view rel = path.substr(WORKSPACE_PREFIX.size());
        if (!rel.empty() && rel.front() == '/') {
            rel.remove_prefix(1);
        }
        return cur_dir / std::filesystem::path(rel);
    }
    return std::filesystem::path(path);
}

bool path_within_in_family(std::string_view candidate,
                           std::string_view root,
                           PathFamily family) {
    const std::string root_key = containment_key_in_family(root, family);
    const std::string target_key = containment_key_in_family(candidate, family);
    const auto root_parts = key_components(root_key);
    const auto target_parts = key_components(target_key);

    if (root_parts.empty()) {
        return false;
    }
    for (auto p : root_parts) {
        if (p == "..") return false;
    }
    for (auto p : target_parts) {
        if (p == "..") return false;
    }
    if (root_parts.size() > target_parts.size()) {
        return false;
    }
    for (std::size_t i = 0; i < root_parts.size(); ++i) {
        if (family == PathFamily::Windows) {
            if (!text_util::eq_ignore_ascii_case(root_parts[i], target_parts[i])) {
                return false;
            }
        } else {
            if (root_parts[i] != target_parts[i]) {
                return false;
            }
        }
    }
    return true;
}

std::optional<std::filesystem::path> resolve_safe_path(std::string_view raw_path,
                                                       std::string_view tool_name,
                                                       ToolError* err_out) {
    const std::filesystem::path raw_root = get_workspace_root();
    auto canonical_root = canonical_existing_prefix(raw_root);
    if (!canonical_root.has_value()) {
        if (err_out) {
            *err_out = ToolError::bad_arguments(
                std::string(tool_name),
                "cannot resolve an existing ancestor of '" + raw_root.string() + "'");
        }
        return std::nullopt;
    }

    std::error_code tmp_ec;
    std::filesystem::path sys_tmp = std::filesystem::temp_directory_path(tmp_ec);
    std::optional<std::filesystem::path> canonical_temp;
    if (!tmp_ec && !sys_tmp.empty()) {
        canonical_temp = canonical_existing_prefix(sys_tmp);
    }

    std::filesystem::path raw_target;
    if (raw_path.size() >= WORKSPACE_PREFIX.size() &&
        raw_path.substr(0, WORKSPACE_PREFIX.size()) == WORKSPACE_PREFIX) {
        std::string_view rel = raw_path.substr(WORKSPACE_PREFIX.size());
        if (!rel.empty() && rel.front() == '/') rel.remove_prefix(1);
        raw_target = raw_root / std::filesystem::path(rel);
    } else {
        std::filesystem::path p(raw_path);
        if (p.is_absolute()) {
            raw_target = std::move(p);
        } else {
            raw_target = raw_root / p;
        }
    }

    auto canonical_target = canonical_existing_prefix(raw_target);
    if (!canonical_target.has_value()) {
        if (err_out) *err_out = escape_denied(raw_path, tool_name);
        return std::nullopt;
    }

    const PathFamily fam = current_path_family();
    const bool in_root = path_within_in_family(canonical_target->string(), canonical_root->string(), fam);
    const bool in_temp =
        canonical_temp.has_value() &&
        path_within_in_family(canonical_target->string(), canonical_temp->string(), fam);
    if (!in_root && !in_temp) {
        if (err_out) *err_out = escape_denied(raw_path, tool_name);
        return std::nullopt;
    }
    return canonical_target;
}

bool write_file_atomic(const std::filesystem::path& target,
                       std::string_view content,
                       std::string* err_out) {
    std::filesystem::path dir = target.parent_path();
    if (dir.empty()) {
        dir = ".";
    }

    const std::string stem = staging_stem(target);
    const auto pid = static_cast<unsigned long>(::getpid());
    std::filesystem::path staged_path;
    int fd = -1;

    for (std::size_t attempt = 0; attempt < STAGING_CREATE_ATTEMPTS; ++attempt) {
        const std::uint64_t seq = g_staging_seq.fetch_add(1, std::memory_order_relaxed);
        const auto nanos = static_cast<unsigned long>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count() %
            1000000000LL);
        std::ostringstream name;
        name << "." << stem << ".tmp." << pid << "." << nanos << "." << seq;
        staged_path = dir / name.str();

        fd = ::open(staged_path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (fd >= 0) {
            break;
        }
        if (errno == EEXIST) {
            continue;
        }
        if (err_out) {
            *err_out = "creating staging file in " + dir.string() + ": " + std::strerror(errno);
        }
        return false;
    }

    if (fd < 0) {
        if (err_out) {
            *err_out = "could not derive a collision-free staging name for " + target.string();
        }
        return false;
    }

    StagedTempGuard staged_guard(staged_path);

    const char* ptr = content.data();
    std::size_t remaining = content.size();
    while (remaining > 0) {
        ssize_t written = ::write(fd, ptr, remaining);
        if (written < 0) {
            if (errno == EINTR) continue;
            if (err_out) {
                *err_out = "staging write to " + staged_path.string() + ": " + std::strerror(errno);
            }
            ::close(fd);
            return false;
        }
        ptr += written;
        remaining -= static_cast<std::size_t>(written);
    }

    // Preserve existing permissions if target already exists.
    struct stat st{};
    if (::stat(target.c_str(), &st) == 0) {
        (void)::fchmod(fd, st.st_mode & 07777);
    }

    (void)::fsync(fd);
    if (::close(fd) != 0) {
        if (err_out) {
            *err_out = "closing staging file " + staged_path.string() + ": " + std::strerror(errno);
        }
        return false;
    }

    std::error_code ren_ec;
    std::filesystem::rename(staged_path, target, ren_ec);
    if (ren_ec) {
        if (err_out) {
            *err_out = "renaming staging file " + staged_path.string() + " onto " +
                       target.string() + ": " + ren_ec.message();
        }
        return false;
    }

    staged_guard.commit();
    return true;
}

std::optional<std::string_view> str_arg(const Json& args,
                                        std::string_view key,
                                        std::string_view tool_name,
                                        ToolError* err_out) {
    auto try_key = [&](std::string_view k) -> std::optional<std::string_view> {
        if (const Json* v = args.get(std::string(k)); v && v->is_string()) {
            return std::string_view(v->as_string());
        }
        return std::nullopt;
    };

    if (auto v = try_key(key); v.has_value()) {
        return v;
    }

    if (key == "path") {
        static constexpr std::array<std::string_view, 13> aliases = {
            "file_path", "filepath", "file", "filename", "file_name",
            "target", "target_file", "dest", "destination",
            "output_file", "output_path", "name", "doc",
        };
        for (auto a : aliases) {
            if (auto v = try_key(a); v.has_value()) return v;
        }
        if (auto v = try_key("path_to_file"); v.has_value()) return v;

        if (tool_name == tool_names::TOOL_WRITE_FILE) {
            if (auto c = try_key("content"); c.has_value()) {
                std::size_t idx = c->find("saved to `");
                if (idx != std::string_view::npos) {
                    std::string_view sub = c->substr(idx + 10);
                    std::size_t end = sub.find('`');
                    if (end != std::string_view::npos) {
                        std::string_view cand = text_util::trim(sub.substr(0, end));
                        if (!cand.empty() &&
                            (cand.find('/') != std::string_view::npos ||
                             cand.find('.') != std::string_view::npos)) {
                            async::log_info("harness::fs",
                                            "write_file: inferred missing `path` ('" +
                                                std::string(cand) + "') from content text");
                            return cand;
                        }
                    }
                }
            }
        }
    } else if (key == "content") {
        static constexpr std::array<std::string_view, 9> aliases = {
            "contents", "text", "code", "body", "file_content",
            "filecontent", "data", "source", "raw",
        };
        for (auto a : aliases) {
            if (auto v = try_key(a); v.has_value()) return v;
        }
    } else if (key == "pattern") {
        static constexpr std::array<std::string_view, 4> aliases = {
            "query", "search", tool_names::TOOL_GLOB, "regex",
        };
        for (auto a : aliases) {
            if (auto v = try_key(a); v.has_value()) return v;
        }
    } else if (key == "old_str") {
        static constexpr std::array<std::string_view, 6> aliases = {
            "old_text", "target", "search", "find", "old", "target_content",
        };
        for (auto a : aliases) {
            if (auto v = try_key(a); v.has_value()) return v;
        }
    } else if (key == "new_str") {
        static constexpr std::array<std::string_view, 5> aliases = {
            "new_text", "replacement", tool_names::TOOL_REPLACE, "new", "replacement_content",
        };
        for (auto a : aliases) {
            if (auto v = try_key(a); v.has_value()) return v;
        }
    } else if (key == "command") {
        static constexpr std::array<std::string_view, 4> aliases = {
            "cmd", "script", "exec", "command_line",
        };
        for (auto a : aliases) {
            if (auto v = try_key(a); v.has_value()) return v;
        }
    }

    if (err_out) {
        if (key == "path" && tool_name == tool_names::TOOL_WRITE_FILE) {
            *err_out = ToolError::bad_arguments(
                std::string(tool_name),
                "missing string field `path`. Specify the target file path in the tool arguments, "
                "e.g. {\"path\": \"docs/report.md\", \"content\": \"...\"}");
        } else {
            *err_out = ToolError::bad_arguments(
                std::string(tool_name),
                "missing string field `" + std::string(key) + "`");
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> usize_arg(const Json& args,
                                     std::string_view key,
                                     std::size_t default_val,
                                     std::string_view tool_name,
                                     ToolError* err_out) {
    const Json* v = args.get(std::string(key));
    if (!v || v->is_null()) {
        return default_val;
    }
    if (auto u = v->as_u64_opt(); u.has_value()) {
        return static_cast<std::size_t>(*u);
    }
    if (auto i = v->as_i64_opt(); i.has_value() && *i >= 0) {
        return static_cast<std::size_t>(*i);
    }
    if (v->is_string()) {
        std::string_view s = v->as_string();
        if (std::size_t nl = s.find('\n'); nl != std::string_view::npos) {
            s = s.substr(0, nl);
        }
        s = text_util::trim(s);
        if (!s.empty()) {
            std::size_t val = 0;
            bool ok = true;
            for (char c : s) {
                if (c < '0' || c > '9') {
                    ok = false;
                    break;
                }
                val = val * 10 + static_cast<std::size_t>(c - '0');
            }
            if (ok) return val;
        }
    }
    if (err_out) {
        *err_out = ToolError::bad_arguments(std::string(tool_name),
                                            "field `" + std::string(key) + "` must be an integer");
    }
    return std::nullopt;
}

DispatchOutcome read_file(const Json& args) {
    ToolError err;
    auto path_sv = str_arg(args, "path", tool_names::TOOL_READ_FILE, &err);
    if (!path_sv.has_value()) return {std::nullopt, std::move(err)};

    auto offset_opt = usize_arg(args, "offset", 0, tool_names::TOOL_READ_FILE, &err);
    if (!offset_opt.has_value()) return {std::nullopt, std::move(err)};

    auto limit_opt =
        usize_arg(args, "limit", READ_FILE_DEFAULT_LIMIT, tool_names::TOOL_READ_FILE, &err);
    if (!limit_opt.has_value()) return {std::nullopt, std::move(err)};

    const std::size_t offset = *offset_opt;
    const std::size_t limit = std::clamp(*limit_opt, READ_FILE_MIN_LIMIT, READ_FILE_MAX_LIMIT);

    auto safe_path = resolve_safe_path(*path_sv, tool_names::TOOL_READ_FILE, &err);
    if (!safe_path.has_value()) return {std::nullopt, std::move(err)};

    std::error_code meta_ec;
    const std::uint64_t file_bytes = std::filesystem::file_size(*safe_path, meta_ec);
    if (meta_ec) {
        return {std::nullopt,
                ToolError::execution("failed to stat '" + safe_path->string() + "': " +
                                     meta_ec.message())};
    }

    const bool over_cap = file_bytes > static_cast<std::uint64_t>(READ_FILE_MAX_BYTES);
    std::ifstream ifs(*safe_path, std::ios::binary);
    if (!ifs) {
        return {std::nullopt,
                ToolError::execution("failed to open '" + safe_path->string() + "'")};
    }

    std::string raw_bytes;
    if (over_cap) {
        raw_bytes.resize(READ_FILE_MAX_BYTES);
        ifs.read(raw_bytes.data(), static_cast<std::streamsize>(READ_FILE_MAX_BYTES));
        raw_bytes.resize(static_cast<std::size_t>(ifs.gcount()));
    } else {
        raw_bytes.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    }
    const std::size_t bytes_read = raw_bytes.size();
    if (over_cap) {
        drop_partial_utf8_tail(raw_bytes);
    }

    const std::string content = utf8_lossy(raw_bytes);
    std::size_t window_chars = 0;
    // Count total characters first to compute clamped start/end.
    (void)slice_utf8_chars(content, 0, 0, window_chars);
    const std::size_t start = std::min(offset, window_chars);
    const std::size_t end = std::min(start + limit, window_chars);
    std::size_t dummy = 0;
    std::string out = slice_utf8_chars(content, start, end, dummy);

    if (over_cap) {
        out.append(read_truncation_footer(file_bytes, bytes_read, window_chars, start, end, offset,
                                          limit));
    } else if (end < window_chars) {
        out.append("\n\n[Showing characters " + std::to_string(start) + "-" + std::to_string(end) +
                   " of " + std::to_string(window_chars) + ". Use offset=" + std::to_string(end) +
                   " to read next chunk]");
    }

    if (start == 0) {
        std::string extra = agents::nested_instructions_for(get_workspace_root(), *safe_path);
        if (!extra.empty()) {
            out.append(extra);
        }
    }

    return {ToolResult::ok(std::move(out)), std::nullopt};
}

DispatchOutcome write_file(const Json& args) {
    ToolError err;
    auto path_sv = str_arg(args, "path", tool_names::TOOL_WRITE_FILE, &err);
    if (!path_sv.has_value()) return {std::nullopt, std::move(err)};
    auto content_sv = str_arg(args, "content", tool_names::TOOL_WRITE_FILE, &err);
    if (!content_sv.has_value()) return {std::nullopt, std::move(err)};

    auto safe_path = resolve_safe_path(*path_sv, tool_names::TOOL_WRITE_FILE, &err);
    if (!safe_path.has_value()) return {std::nullopt, std::move(err)};

    std::error_code ec;
    const bool already_exists = std::filesystem::exists(*safe_path, ec);
    if (safe_path->has_parent_path() && !safe_path->parent_path().empty()) {
        std::filesystem::create_directories(safe_path->parent_path(), ec);
        if (ec) {
            return {std::nullopt,
                    ToolError::execution("creating parent directories for " + safe_path->string() +
                                         ": " + ec.message())};
        }
        (void)::chmod(safe_path->parent_path().c_str(), 0755);
    }

    std::string write_err;
    if (!write_file_atomic(*safe_path, *content_sv, &write_err)) {
        return {std::nullopt, ToolError::execution(write_err)};
    }

    if (!already_exists) {
        manager::record_created_marmel_file(*safe_path);
    }

    return {ToolResult::ok("wrote " + std::to_string(content_sv->size()) + " bytes to " +
                           std::string(*path_sv)),
            std::nullopt};
}

DispatchOutcome replace(const Json& args) {
    ToolError err;
    auto path_sv = str_arg(args, "path", tool_names::TOOL_REPLACE, &err);
    if (!path_sv.has_value()) return {std::nullopt, std::move(err)};
    auto old_sv = str_arg(args, "old_str", tool_names::TOOL_REPLACE, &err);
    if (!old_sv.has_value()) return {std::nullopt, std::move(err)};
    auto new_sv = str_arg(args, "new_str", tool_names::TOOL_REPLACE, &err);
    if (!new_sv.has_value()) return {std::nullopt, std::move(err)};

    std::string mode = "exact";
    if (const Json* m = args.get("mode"); m != nullptr && !m->is_null()) {
        if (!m->is_string() || (m->as_string() != "exact" && m->as_string() != "regex")) {
            return {ToolResult::err("mode must be 'exact' or 'regex'"), std::nullopt};
        }
        mode = m->as_string();
    }

    std::optional<regex::Regex> compiled_regex;
    std::uint64_t expected_matches = 0;

    if (mode == "regex") {
        const Json* exp = args.get("expected_matches");
        std::optional<std::uint64_t> exp_u;
        if (exp) {
            if (auto u = exp->as_u64_opt(); u.has_value() && *u > 0) {
                exp_u = *u;
            } else if (auto i = exp->as_i64_opt(); i.has_value() && *i > 0) {
                exp_u = static_cast<std::uint64_t>(*i);
            }
        }
        if (!exp_u.has_value()) {
            return {ToolResult::err("regex mode requires expected_matches as a positive integer"),
                    std::nullopt};
        }
        expected_matches = *exp_u;

        std::string re_err;
        compiled_regex = regex::Regex::compile(*old_sv, &re_err);
        if (!compiled_regex.has_value()) {
            return {ToolResult::err("Invalid regex: " + re_err), std::nullopt};
        }
    } else if (const Json* em = args.get("expected_matches"); em && !em->is_null()) {
        return {ToolResult::err("expected_matches is only supported in regex mode"), std::nullopt};
    }

    auto safe_path = resolve_safe_path(*path_sv, tool_names::TOOL_REPLACE, &err);
    if (!safe_path.has_value()) return {std::nullopt, std::move(err)};

    auto target_lock = lock_path_shard(*safe_path);

    std::ifstream ifs(*safe_path, std::ios::binary);
    if (!ifs) {
        return {std::nullopt,
                ToolError::execution("failed to read '" + safe_path->string() + "'")};
    }
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    ifs.close();

    if (compiled_regex.has_value()) {
        auto [new_content, count] = compiled_regex->replace_all_counted(content, *new_sv);
        if (static_cast<std::uint64_t>(count) != expected_matches) {
            return {ToolResult::err("Regex matched " + std::to_string(count) + " times in " +
                                    std::string(*path_sv) + "; expected " +
                                    std::to_string(expected_matches) + ". File unchanged."),
                    std::nullopt};
        }
        std::string write_err;
        if (!write_file_atomic(*safe_path, new_content, &write_err)) {
            return {std::nullopt, ToolError::execution(write_err)};
        }
        return {ToolResult::ok("replace applied (" + std::to_string(count) + " matches)"),
                std::nullopt};
    }

    // Exact literal mode
    if (old_sv->empty()) {
        return {ToolResult::err("old_str must not be empty"), std::nullopt};
    }
    std::size_t count = 0;
    std::size_t first_pos = std::string::npos;
    std::size_t search_pos = 0;
    while (true) {
        std::size_t pos = content.find(*old_sv, search_pos);
        if (pos == std::string::npos) break;
        if (count == 0) first_pos = pos;
        ++count;
        search_pos = pos + old_sv->size();
    }

    if (count == 0) {
        return {ToolResult::err("old_str not found in file: " + std::string(*path_sv)),
                std::nullopt};
    }
    if (count > 1) {
        return {ToolResult::err("old_str is ambiguous (matches " + std::to_string(count) +
                                " times in " + std::string(*path_sv) +
                                "). Provide more unique surrounding context."),
                std::nullopt};
    }

    std::string new_content;
    new_content.reserve(content.size() - old_sv->size() + new_sv->size());
    new_content.append(content, 0, first_pos);
    new_content.append(*new_sv);
    new_content.append(content, first_pos + old_sv->size(), std::string::npos);

    std::string write_err;
    if (!write_file_atomic(*safe_path, new_content, &write_err)) {
        return {std::nullopt, ToolError::execution(write_err)};
    }
    return {ToolResult::ok("replace applied"), std::nullopt};
}

} // namespace marmel::harness::fs

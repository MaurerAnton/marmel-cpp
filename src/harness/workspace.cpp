// SPDX-License-Identifier: AGPL-3.0-only
// Centralized .marmel workspace ownership, log rotation, git repository
// metadata inspection, and git workspace prompt formatting.
// Rust origin: src/harness/workspace.rs.

#include "marmel/harness/workspace.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"

namespace marmel::harness::workspace {

namespace {

std::string_view trim_ws(std::string_view s) noexcept {
    return text_util::trim(s);
}

std::optional<std::filesystem::path> normalize_lexically(const std::filesystem::path& path) {
    std::vector<std::filesystem::path> parts;
    for (const auto& component : path) {
        if (component == component.root_name()) {
            if (!component.empty()) {
                parts.push_back(component);
            }
        } else if (component == component.root_directory()) {
            parts.push_back(component);
        } else if (component == ".") {
            // Skip current-dir components.
        } else if (component == "..") {
            if (!parts.empty()) {
                const auto& last = parts.back();
                const bool is_anchor = last == last.root_name() ||
                                       last == last.root_directory();
                if (!is_anchor) {
                    parts.pop_back();
                    continue;
                }
            }
            parts.push_back(component);
        } else {
            parts.push_back(component);
        }
    }
    std::filesystem::path clean;
    for (const auto& part : parts) {
        clean /= part;
    }
    return clean;
}

std::optional<std::filesystem::path> read_gitdir_reference(const std::filesystem::path& dot_git) {
    std::ifstream in(dot_git, std::ios::binary);
    if (!in.is_open()) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string raw = ss.str();

    constexpr std::string_view prefix = "gitdir:";
    if (raw.size() < prefix.size() ||
        std::string_view(raw.data(), prefix.size()) != prefix) {
        return std::nullopt;
    }
    std::string_view target = trim_ws(std::string_view(raw).substr(prefix.size()));
    if (target.empty()) {
        return std::nullopt;
    }
    std::filesystem::path candidate{std::string(target)};
    std::filesystem::path joined;
    if (candidate.is_absolute()) {
        joined = candidate;
    } else {
        auto parent = dot_git.parent_path();
        if (parent.empty()) return std::nullopt;
        joined = parent / candidate;
    }
    auto resolved = normalize_lexically(joined);
    if (!resolved.has_value()) return std::nullopt;
    std::error_code ec;
    if (std::filesystem::is_directory(*resolved, ec) && !ec) {
        return resolved;
    }
    return std::nullopt;
}

std::optional<std::string> read_head_branch(const std::filesystem::path& git_dir) {
    std::ifstream in(git_dir / "HEAD", std::ios::binary);
    if (!in.is_open()) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string head = ss.str();

    std::string_view chosen;
    bool found = false;
    std::string_view sv(head);
    std::size_t pos = 0;
    while (pos <= sv.size()) {
        std::size_t nl = sv.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
                                    ? sv.substr(pos)
                                    : sv.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        std::string_view trimmed = trim_ws(line);
        if (!trimmed.empty()) {
            chosen = trimmed;
            found = true;
            break;
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    if (!found) return std::nullopt;

    constexpr std::string_view ref_prefix = "ref:";
    if (chosen.size() >= ref_prefix.size() &&
        chosen.substr(0, ref_prefix.size()) == ref_prefix) {
        std::string_view reference = trim_ws(chosen.substr(ref_prefix.size()));
        if (reference.empty()) return std::nullopt;
        constexpr std::string_view heads_prefix = "refs/heads/";
        if (reference.size() >= heads_prefix.size() &&
            reference.substr(0, heads_prefix.size()) == heads_prefix) {
            return std::string(reference.substr(heads_prefix.size()));
        }
        return std::string(reference);
    }
    return std::string("HEAD (detached)");
}

std::optional<std::size_t> count_linked_worktrees(const std::filesystem::path& git_dir) {
    std::error_code ec;
    std::filesystem::directory_iterator it(git_dir / "worktrees", ec);
    if (ec) return std::nullopt;
    std::size_t count = 0;
    for (const auto& entry : it) {
        (void)entry;
        ++count;
    }
    return count;
}

long current_process_id() noexcept {
#ifdef _WIN32
    return static_cast<long>(_getpid());
#else
    return static_cast<long>(::getpid());
#endif
}

} // namespace

std::optional<Workspace> Workspace::create_default(std::string* err_out) {
    Workspace ws;
    if (!ws.ensure_writable(err_out)) {
        return std::nullopt;
    }
    return ws;
}

std::optional<std::filesystem::path> Workspace::prompt_path_for_task(
    std::string_view tid, task_id::TaskIdError* err_out) const {
    std::string_view clean = task_id::normalize_task_id_ref(tid);
    auto id = task_id::validate_task_id_owned(clean, err_out);
    if (!id.has_value()) {
        return std::nullopt;
    }
    return prompts_dir() / (*id + ".md");
}

bool Workspace::ensure_writable(std::string* err_out) const {
    std::error_code ec;
    std::filesystem::create_directories(root_, ec);
    if (ec) {
        if (err_out) {
            *err_out = "creating workspace dir " + root_.string() + ": " + ec.message();
        }
        return false;
    }
    std::filesystem::path probe =
        root_ / (".marmel_probe_" + std::to_string(current_process_id()));
    {
        std::ofstream out(probe, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            if (err_out) {
                *err_out = "workspace " + root_.string() + " is not writable";
            }
            return false;
        }
        out.write("marmel-write-probe", 18);
        out.flush();
        if (!out.good()) {
            if (err_out) {
                *err_out = "workspace " + root_.string() + " is not writable";
            }
            return false;
        }
    }
    ec.clear();
    std::filesystem::remove(probe, ec);
    if (ec) {
        if (err_out) {
            *err_out = "cleaning up probe file " + probe.string() + ": " + ec.message();
        }
        return false;
    }
    return true;
}

std::filesystem::path backup_path(const std::filesystem::path& path, std::uint32_t n) {
    std::filesystem::path out = path;
    out += "." + std::to_string(n);
    return out;
}

void rotate_log_file(const std::filesystem::path& path,
                     std::uint64_t max_bytes,
                     std::uint32_t backups) {
    std::error_code ec;
    auto size = std::filesystem::file_size(path, ec);
    if (ec) return;
    if (max_bytes > 0 && size <= max_bytes) {
        return;
    }
    if (backups > 1) {
        for (std::uint32_t i = backups - 1; i >= 1; --i) {
            std::error_code ren_ec;
            std::filesystem::rename(backup_path(path, i), backup_path(path, i + 1), ren_ec);
        }
    }
    {
        std::error_code ren_ec;
        std::filesystem::rename(path, backup_path(path, 1), ren_ec);
    }
    {
        std::ofstream touch(path, std::ios::binary | std::ios::app);
    }
}

GitWorkspace detect_git_workspace(const std::filesystem::path& root) {
    GitWorkspace detected;
    std::error_code ec;
    if (std::filesystem::is_directory(root, ec) && !ec) {
        detected.inspected_root = root;
    } else {
        return detected;
    }

    const std::filesystem::path& inspected = *detected.inspected_root;
    std::filesystem::path dir = inspected;
    while (!dir.empty()) {
        std::filesystem::path dot_git = dir / ".git";
        std::error_code st_ec;
        auto st = std::filesystem::status(dot_git, st_ec);
        if (!st_ec && std::filesystem::exists(st)) {
            detected.is_git_repo = true;
            detected.git_root = dir;
            if (std::filesystem::is_directory(st)) {
                detected.git_dir = dot_git;
            } else {
                detected.git_dir = read_gitdir_reference(dot_git);
            }
            break;
        }
        std::filesystem::path parent = dir.parent_path();
        if (parent == dir) {
            break;
        }
        dir = std::move(parent);
    }

    if (detected.git_dir.has_value()) {
        const auto git_dir = *detected.git_dir;
        detected.branch = read_head_branch(git_dir);
        detected.worktree_count = count_linked_worktrees(git_dir);
    }
    return detected;
}

std::string format_git_prompt_block(const GitWorkspace& git) {
    if (git.is_git_repo) {
        const std::filesystem::path* root_ptr =
            git.git_root.has_value() ? &(*git.git_root)
                                     : (git.inspected_root.has_value() ? &(*git.inspected_root)
                                                                       : nullptr);
        std::string root = root_ptr ? root_ptr->string() : std::string("unknown");
        std::string branch = git.branch.has_value() ? *git.branch : std::string("unknown");
        std::string worktrees;
        if (git.worktree_count.has_value()) {
            worktrees = " (linked worktrees: " + std::to_string(*git.worktree_count) + ")";
        }
        return "\n## Git workspace state\n"
               "- The workspace IS a git repository: root `" +
               root + "`, branch `" + branch + "`" + worktrees + "\n"
               "- Prefer an isolated `git worktree` for this session's work, created only under the "
               "gitignored in-root `.worktrees/<branch>`, and always address it as `git -C <path>` "
               "\xE2\x80\x94 the `git_workflow` skill and your role prompt own the full procedure.\n"
               "- Keep commits small and frequent; never commit `.marmel/`.\n";
    }
    if (!git.inspected_root.has_value()) {
        return {};
    }
    std::string root = git.inspected_root->string();
    return "\n## Git workspace state\n"
           "- The workspace is NOT a git repository (no `.git` entry at `" +
           root + "` or above it).\n"
           "- For a new project here, before real work starts: `git init`, write a `.gitignore` "
           "covering `.marmel/`, then make an initial commit.\n"
           "- The `git_workflow` skill and your role prompt own the full procedure.\n";
}

} // namespace marmel::harness::workspace

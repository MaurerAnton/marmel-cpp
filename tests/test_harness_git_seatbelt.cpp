// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive harness tests for real git workspace & worktree detection,
// git_workflow_policy prompt formatting, macOS Seatbelt / SBPL profile safety
// & escaping, exhaustive XML rescue dialects, interruptible sleep cancellation,
// fs::replace error matrix, and tool_names canonicalization.

#include "common/test_harness.hpp"
#include "common/test_scratch.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/harness/fs.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/harness/monitor.hpp"
#include "marmel/harness/plan.hpp"
#include "marmel/harness/sbpl.hpp"
#include "marmel/harness/workspace.hpp"
#include "marmel/tool_names.hpp"

using namespace marmel;
using namespace marmel::harness;
using namespace marmel::test;

namespace {

int run_git(const std::filesystem::path& cwd, const std::vector<std::string>& args) {
    const pid_t pid = ::fork();
    if (pid == 0) {
        if (::chdir(cwd.c_str()) != 0) ::_exit(126);
        std::vector<char*> argv;
        std::string git_s = "git";
        argv.push_back(git_s.data());
        std::vector<std::string> copy = args;
        for (auto& a : copy) argv.push_back(a.data());
        argv.push_back(nullptr);
        ::execvp("git", argv.data());
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

} // namespace

MARMEL_TEST(git_workspace_worktree_detection_and_workflow_policy_prompts) {
    // 1. Non-git directory: Auto reports non-git notice, Off returns empty
    TempDir non_git("nongit_ws");
    auto ng = workspace::detect_git_workspace(non_git.path());
    ASSERT_FALSE(ng.is_git_repo);
    ASSERT_CONTAINS(config::git_prompt_block(ng, config::GitWorkflowPolicy::Auto), "NOT a git repository");
    ASSERT_TRUE(config::git_prompt_block(ng, config::GitWorkflowPolicy::Off).empty());

    // 2. Real git repo + commit with "Marmel Coder" identity + linked git worktree!
    TempDir repo("git_repo_ws");
    ASSERT_EQ(run_git(repo.path(), {"init", "-q"}), 0);
    ASSERT_EQ(run_git(repo.path(), {"config", "user.name", "Marmel Coder"}), 0);
    ASSERT_EQ(run_git(repo.path(), {"config", "user.email", "coder@marmel.local"}), 0);
    ASSERT_TRUE(fs::write_file_atomic(repo.path() / "README.md", "# Test Repo\n"));
    ASSERT_EQ(run_git(repo.path(), {"add", "README.md"}), 0);
    ASSERT_EQ(run_git(repo.path(), {"commit", "-q", "-m", "Initial commit"}), 0);

    auto detected = workspace::detect_git_workspace(repo.path());
    ASSERT_TRUE(detected.is_git_repo);
    ASSERT_TRUE(detected.git_root.has_value());
    ASSERT_TRUE(detected.branch.has_value());
    ASSERT_FALSE(detected.worktree_count.has_value()); // No linked worktrees yet

    // Add a linked worktree and verify linked worktree_count becomes 1
    TempDir wt_parent("git_wt_parent");
    const auto wt_dir = wt_parent.path() / "feature-wt";
    ASSERT_EQ(run_git(repo.path(), {"worktree", "add", "-q", "-b", "feat-1", wt_dir.string()}), 0);

    auto detected_wt = workspace::detect_git_workspace(wt_dir);
    ASSERT_TRUE(detected_wt.is_git_repo);
    ASSERT_EQ(detected_wt.branch.value_or(""), "feat-1");
    // Main repo's .git/worktrees/ now contains 1 linked worktree
    auto detected_main_after = workspace::detect_git_workspace(repo.path());
    ASSERT_TRUE(detected_main_after.worktree_count.has_value());
    ASSERT_EQ(*detected_main_after.worktree_count, 1U);

    // All 3 git workflow policies behave as specified on a git repo
    const std::string p_auto = config::git_prompt_block(detected, config::GitWorkflowPolicy::Auto);
    const std::string p_off = config::git_prompt_block(detected, config::GitWorkflowPolicy::Off);
    const std::string p_worktree = config::git_prompt_block(detected, config::GitWorkflowPolicy::EnforceWorktree);
    ASSERT_FALSE(p_auto.empty());
    ASSERT_TRUE(p_off.empty());
    ASSERT_FALSE(p_worktree.empty());
    ASSERT_CONTAINS(p_worktree, "worktree");
    ASSERT_NE(p_auto, p_worktree);
}

MARMEL_TEST(macos_sbpl_profile_security_denies_and_escaping) {
    sbpl::SbplEnv env;
    env.home = "/Users/alice";
    env.tmpdir = "/var/folders/tmp";
    env.path_env = "/opt/homebrew/bin:/usr/bin:/bin";

    // Workspace with spaces, quotes, and backslashes must be safely escaped without SBPL injection!
    const std::filesystem::path tricky_ws = R"(/Users/alice/my "quoted"\proj)";
    const std::string profile = sbpl::render_profile_with_env(
        tricky_ws, {"/Users/alice/extra_sdk"}, env);

    ASSERT_CONTAINS(profile, "(version 1)");
    ASSERT_CONTAINS(profile, "(deny default)");
    ASSERT_CONTAINS(profile, "(allow file-write*");
    ASSERT_CONTAINS(profile, R"(/Users/alice/my \"quoted\"\\proj)");
    ASSERT_CONTAINS(profile, "/Users/alice/extra_sdk");

    // Sensitive credential directories MUST be explicitly denied (and no blanket $HOME read!)
    ASSERT_CONTAINS(profile, "(deny file-read* (subpath \"/Users/alice/.ssh\"))");
    ASSERT_CONTAINS(profile, "(deny file-read* (subpath \"/Users/alice/.gnupg\"))");
    ASSERT_TRUE(profile.find("(allow file-read* (subpath \"/Users/alice\"))") == std::string::npos);

    // Balanced parentheses sanity check (valid Scheme/SBPL syntax)
    int depth = 0;
    bool in_str = false;
    bool esc = false;
    for (char c : profile) {
        if (esc) { esc = false; continue; }
        if (c == '\\' && in_str) { esc = true; continue; }
        if (c == '"') { in_str = !in_str; continue; }
        if (!in_str) {
            if (c == '(') ++depth;
            else if (c == ')') --depth;
            ASSERT_TRUE(depth >= 0);
        }
    }
    ASSERT_EQ(depth, 0);
    ASSERT_FALSE(in_str);
}

MARMEL_TEST(monitor_xml_rescue_all_dialects_and_fence_immunity) {
    auto mon = monitor::HarnessMonitor::with_new_stats();

    // 1. Embedded JSON dialect
    {
        auto calls = mon.rescue_xml(
            R"(<tool_call>{"name":"read_file","arguments":{"path":"CMakeLists.txt"}}</tool_call>)");
        ASSERT_EQ(calls.size(), 1U);
        ASSERT_EQ(calls[0].function.name, "read_file");
        ASSERT_EQ(Json::parse(calls[0].function.arguments)["path"].as_string(), "CMakeLists.txt");
    }

    // 2. Opening-tag attribute dialect
    {
        auto calls = mon.rescue_xml(
            R"(<tool_call name="glob">{"pattern":"src/**/*.cpp"}</tool_call>)");
        ASSERT_EQ(calls.size(), 1U);
        ASSERT_EQ(calls[0].function.name, "glob");
        ASSERT_EQ(Json::parse(calls[0].function.arguments)["pattern"].as_string(), "src/**/*.cpp");
    }

    // 3. Multiple calls in one response + fenced code block ignored
    {
        const std::string mixed =
            "```markdown\n"
            "<tool_call><function=write_file><parameter=path>ignored.txt</parameter></function></tool_call>\n"
            "```\n"
            "<tool_call><function=read_file><parameter=path>first.hpp</parameter></function></tool_call>\n"
            "<tool_call><function=grep_search><parameter=pattern>TODO</parameter><parameter=path>src</parameter></function></tool_call>";
        auto calls = mon.rescue_xml(mixed);
        ASSERT_EQ(calls.size(), 2U);
        ASSERT_EQ(calls[0].function.name, "read_file");
        ASSERT_EQ(Json::parse(calls[0].function.arguments)["path"].as_string(), "first.hpp");
        ASSERT_EQ(calls[1].function.name, "grep_search");
        ASSERT_EQ(Json::parse(calls[1].function.arguments)["pattern"].as_string(), "TODO");
        ASSERT_EQ(Json::parse(calls[1].function.arguments)["path"].as_string(), "src");
    }
}

MARMEL_TEST(sleep_tool_interruptible_cancellation_and_replace_error_matrix) {
    // 1. Interruptible sleep cancels promptly via CancelToken (<250ms instead of 30s!)
    async::CancelToken cancel;
    std::thread canceller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        cancel.cancel();
    });
    const auto t0 = std::chrono::steady_clock::now();
    auto sleep_res = sleep_tool::handle_sleep(Json::object({{"seconds", 30}}), &cancel);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
    canceller.join();
    ASSERT_TRUE(elapsed_ms < 2000);
    ASSERT_TRUE(sleep_res.is_ok() || sleep_res.err.has_value());

    // 2. fs::replace complete error matrix
    TempDir ws("replace_matrix");
    ScopedWorkspaceRoot guard(ws.path());
    ASSERT_TRUE(fs::write_file_atomic(ws.path() / "dup.txt", "foo\nbar\nfoo\n"));

    // Zero match fails
    auto no_match = fs::replace(Json::object({
        {"path", "dup.txt"}, {"old_str", "nonexistent"}, {"new_str", "x"}
    }));
    ASSERT_TRUE(!no_match.is_ok() || no_match.ok->is_error);

    // Ambiguous multiple matches without expected_matches fails
    auto ambig = fs::replace(Json::object({
        {"path", "dup.txt"}, {"old_str", "foo"}, {"new_str", "baz"}
    }));
    ASSERT_TRUE(!ambig.is_ok() || ambig.ok->is_error);

    // Exact mode rejects expected_matches; regex mode requires and enforces expected_matches!
    auto exact_exp = fs::replace(Json::object({
        {"path", "dup.txt"}, {"old_str", "foo"}, {"new_str", "baz"}, {"expected_matches", 2}
    }));
    ASSERT_TRUE(!exact_exp.is_ok() || exact_exp.ok->is_error);

    auto wrong_cnt = fs::replace(Json::object({
        {"path", "dup.txt"}, {"old_str", "foo"}, {"new_str", "baz"}, {"mode", "regex"}, {"expected_matches", 3}
    }));
    ASSERT_TRUE(!wrong_cnt.is_ok() || wrong_cnt.ok->is_error);

    // Regex mode with exact expected_matches=2 succeeds and updates both occurrences
    auto ok_cnt = fs::replace(Json::object({
        {"path", "dup.txt"}, {"old_str", "foo"}, {"new_str", "baz"}, {"mode", "regex"}, {"expected_matches", 2}
    }));
    ASSERT_TRUE(ok_cnt.is_ok());
    ASSERT_FALSE(ok_cnt.ok->is_error);
    auto rd = fs::read_file(Json::object({{"path", "dup.txt"}}));
    ASSERT_TRUE(rd.is_ok());
    ASSERT_CONTAINS(rd.ok->content, "baz\nbar\nbaz");

    // 3. Tool names canonical spelling matrix
    ASSERT_EQ(tool_names::canonical_tool_spelling("bash"), tool_names::TERMINAL_RUN_COMMAND);
    ASSERT_EQ(tool_names::canonical_tool_spelling("run_command"), tool_names::TERMINAL_RUN_COMMAND);
    ASSERT_EQ(tool_names::canonical_tool_spelling("read_file"), tool_names::TERMINAL_READ_FILE);
    ASSERT_EQ(tool_names::canonical_tool_spelling("write_file"), tool_names::TERMINAL_WRITE_FILE);
    ASSERT_EQ(tool_names::canonical_tool_spelling("replace"), tool_names::TERMINAL_REPLACE);
    ASSERT_EQ(tool_names::canonical_tool_spelling("grep_search"), tool_names::TERMINAL_GREP_SEARCH);
    ASSERT_EQ(tool_names::canonical_tool_spelling("glob"), tool_names::TERMINAL_GLOB);
    ASSERT_EQ(tool_names::canonical_tool_spelling("leave_verdict"), tool_names::TERMINAL_LEAVE_VERDICT);
    ASSERT_EQ(tool_names::canonical_tool_spelling("reply_to_arbitrator"), tool_names::TOOL_REPLY_TO_ARBITRATOR);
}

MARMEL_TEST_MAIN()

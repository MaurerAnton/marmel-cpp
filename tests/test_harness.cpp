// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive unit & integration tests for harness: workspace confinement,
// fs tools (read_file/write_file/replace), gitignore-aware grep_search & glob,
// XML rescue & repetition monitor, real POSIX PTY sessions, and Linux Landlock
// + macOS Seatbelt/SBPL sandbox enforcement.

#include "common/test_harness.hpp"
#include "common/test_scratch.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <fstream>
#include <thread>

#include "marmel/harness/fs.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/harness/monitor.hpp"
#include "marmel/harness/pty.hpp"
#include "marmel/harness/sandbox.hpp"
#include "marmel/harness/sbpl.hpp"
#include "marmel/harness/search.hpp"
#include "marmel/tool_names.hpp"

using namespace marmel;
using namespace marmel::harness;
using namespace marmel::test;

MARMEL_TEST(fs_path_family_confinement_and_symlink_escape) {
    ASSERT_TRUE(fs::path_within_in_family("/work/src/a.cpp", "/work", fs::PathFamily::Unix));
    ASSERT_FALSE(fs::path_within_in_family("/work2/src/a.cpp", "/work", fs::PathFamily::Unix));
    ASSERT_TRUE(fs::path_within_in_family(R"(C:\Work\Src\a.cpp)", R"(c:\work)", fs::PathFamily::Windows));
    ASSERT_FALSE(fs::path_within_in_family(R"(C:\Work2\a.cpp)", R"(C:\Work)", fs::PathFamily::Windows));
    ASSERT_EQ(fs::strip_windows_path_prefix(R"(\\?\C:\foo)"), R"(C:\foo)");

    TempDir ws("marmel_ws_confine");
    // Create a symlink to an absolute path outside BOTH workspace and /tmp (since /tmp is explicitly allow-listed upstream)
    std::filesystem::create_symlink("/etc/hosts", ws.path() / "escape_link.txt");

    ScopedWorkspaceRoot guard(ws.path());
    ToolError err;
    ASSERT_FALSE(fs::resolve_safe_path("/etc/passwd", "read_file", &err).has_value());
    ASSERT_FALSE(fs::resolve_safe_path("../../../../../../etc/passwd", "read_file", &err).has_value());
    ASSERT_FALSE(fs::resolve_safe_path("escape_link.txt", "read_file", &err).has_value());
    ASSERT_TRUE(fs::resolve_safe_path("sub/new_file.txt", "write_file", &err).has_value());
}

MARMEL_TEST(fs_write_read_truncation_and_replace) {
    TempDir ws("marmel_fs_tools");
    ScopedWorkspaceRoot guard(ws.path());

    // Atomic write_file
    auto wr = fs::write_file(Json::object({
        {"path", "hello.txt"},
        {"content", "alpha 1\nbeta 2\ngamma 3\n"}
    }));
    ASSERT_TRUE(wr.is_ok());

    // Exact read_file
    auto rd = fs::read_file(Json::object({
        {"path", "hello.txt"},
        {"offset", 0},
        {"limit", 4000}
    }));
    ASSERT_TRUE(rd.is_ok());
    ASSERT_CONTAINS(rd.ok->content, "alpha 1");
    ASSERT_CONTAINS(rd.ok->content, "gamma 3");

    // Structured 262144-byte truncation marker
    std::string huge(fs::READ_FILE_MAX_BYTES + 10000, 'x');
    ASSERT_TRUE(fs::write_file_atomic(ws.path() / "huge.txt", huge));
    auto rd_huge = fs::read_file(Json::object({{"path", "huge.txt"}}));
    ASSERT_TRUE(rd_huge.is_ok());
    ASSERT_CONTAINS(rd_huge.ok->content, std::string(fs::READ_FILE_TRUNCATION_MARKER));

    // Exact & regex replace
    auto rep1 = fs::replace(Json::object({
        {"path", "hello.txt"},
        {"old_str", "beta 2"},
        {"new_str", "BETA TWO"}
    }));
    ASSERT_TRUE(rep1.is_ok());
    ASSERT_FALSE(rep1.ok->is_error);

    auto rep2 = fs::replace(Json::object({
        {"path", "hello.txt"},
        {"old_str", R"(([a-z]+)\s+(\d+))"},
        {"new_str", "$1=$2"},
        {"mode", "regex"},
        {"expected_matches", 2}
    }));
    ASSERT_TRUE(rep2.is_ok());
    ASSERT_FALSE(rep2.ok->is_error);

    auto rd2 = fs::read_file(Json::object({{"path", "hello.txt"}}));
    ASSERT_TRUE(rd2.is_ok());
    ASSERT_CONTAINS(rd2.ok->content, "alpha=1");
    ASSERT_CONTAINS(rd2.ok->content, "BETA TWO");
    ASSERT_CONTAINS(rd2.ok->content, "gamma=3");
}

MARMEL_TEST(search_gitignore_grep_and_brace_glob) {
    TempDir ws("marmel_search");
    ScopedWorkspaceRoot guard(ws.path());

    ASSERT_TRUE(fs::write_file_atomic(ws.path() / ".gitignore", "ignored_dir/\n*.log\n"));
    std::filesystem::create_directories(ws.path() / "src");
    std::filesystem::create_directories(ws.path() / "ignored_dir");
    ASSERT_TRUE(fs::write_file_atomic(ws.path() / "src/a.cpp", "int needle_val = 42;\n"));
    ASSERT_TRUE(fs::write_file_atomic(ws.path() / "src/a.hpp", "extern int needle_val;\n"));
    ASSERT_TRUE(fs::write_file_atomic(ws.path() / "debug.log", "needle_val in log\n"));
    ASSERT_TRUE(fs::write_file_atomic(ws.path() / "ignored_dir/x.cpp", "needle_val ignored\n"));

    // Brace expansion unit check
    auto expanded = search::expand_braces("src/*.{cpp,hpp}");
    ASSERT_TRUE(expanded.has_value());
    ASSERT_EQ(expanded->size(), 2U);
    ASSERT_TRUE(search::glob_match("src/**/*.cpp", "src/a.cpp"));
    ASSERT_FALSE(search::glob_match("src/**/*.cpp", "src/a.hpp"));

    // glob respects .gitignore and expands braces
    auto g = search::glob(Json::object({{"pattern", "**/*.{cpp,hpp}"}}));
    ASSERT_TRUE(g.is_ok());
    ASSERT_CONTAINS(g.ok->content, "src/a.cpp");
    ASSERT_CONTAINS(g.ok->content, "src/a.hpp");
    ASSERT_TRUE(g.ok->content.find("ignored_dir") == std::string::npos);

    // grep_search respects .gitignore
    auto gr = search::grep_search(Json::object({{"pattern", "needle_val"}}));
    ASSERT_TRUE(gr.is_ok());
    ASSERT_CONTAINS(gr.ok->content, "src/a.cpp");
    ASSERT_TRUE(gr.ok->content.find("debug.log") == std::string::npos);
    ASSERT_TRUE(gr.ok->content.find("ignored_dir") == std::string::npos);
}

MARMEL_TEST(monitor_xml_rescue_and_repetition_breakers) {
    auto mon = monitor::HarnessMonitor::with_new_stats();

    // Ignores XML examples inside fenced markdown code blocks, rescues real XML tool call
    std::string text =
        "Example:\n```xml\n<tool_call><function=read_file><parameter=path>fake.txt</parameter></function></tool_call>\n```\n"
        "Now executing:\n"
        "<tool_call><function=read_file><parameter=path>real.txt</parameter></function></tool_call>";
    auto rescued = mon.rescue_xml(text);
    ASSERT_EQ(rescued.size(), 1U);
    ASSERT_EQ(rescued[0].function.name, "read_file");
    Json args = Json::parse(rescued[0].function.arguments);
    ASSERT_EQ(args["path"].as_string(), "real.txt");

    // Semantic tool repetition ignores JSON key ordering
    monitor::ToolRepetitionDetector trd(3);
    ASSERT_EQ(trd.evaluate({"read_file", Json::parse(R"({"a":1,"b":2})")}), monitor::Intervention::None);
    ASSERT_EQ(trd.evaluate({"read_file", Json::parse(R"({"b":2,"a":1})")}), monitor::Intervention::None);
    ASSERT_NE(trd.evaluate({"read_file", Json::parse(R"({"a":1,"b":2})")}), monitor::Intervention::None);

    // Streamed text repetition breaker
    monitor::RepetitionDetector text_rep(4, 5);
    ASSERT_FALSE(text_rep.is_repeating());
    for (int i = 0; i < 6; ++i) text_rep.push("repeat_me_now ");
    ASSERT_TRUE(text_rep.is_repeating());
}

MARMEL_TEST(pty_shared_buffer_and_real_interactive_session) {
    // 256 KiB ring truncation invariant
    pty::SharedBuffer ring;
    std::string chunk(100 * 1024, 'A');
    ring.push(chunk);
    ring.push(chunk);
    ring.push(chunk);
    ASSERT_TRUE(ring.truncated());
    ASSERT_TRUE(ring.retained_bytes() <= pty::PTY_OUTPUT_BUFFER_CAP);
    std::uint64_t dropped = 0;
    std::string out = ring.read_unread(&dropped);
    ASSERT_TRUE(dropped > 0);
    ASSERT_FALSE(out.empty());

    // Real one-shot run_command + interactive PTY round-trip
    TempDir ws("marmel_pty_ws");
    ScopedWorkspaceRoot guard(ws.path());

    auto rc = pty::run_command(Json::object({{"command", "echo MARMEL_CMD_OK"}}));
    ASSERT_TRUE(rc.is_ok());
    ASSERT_CONTAINS(rc.ok->content, "MARMEL_CMD_OK");

    auto sp = pty::pty_spawn(Json::object({{"command", "cat"}}));
    ASSERT_TRUE(sp.is_ok());
    // Extract numeric session ID from output
    std::string id_str;
    for (char c : sp.ok->content) {
        if (c >= '0' && c <= '9') {
            id_str.push_back(c);
        } else if (!id_str.empty()) {
            break;
        }
    }
    ASSERT_FALSE(id_str.empty());
    int sid = std::stoi(id_str);

    auto wr = pty::pty_write(Json::object({{"session_id", sid}, {"input", "HELLO_PTY\n"}}));
    ASSERT_TRUE(wr.is_ok());

    std::string accumulated = wr.ok->content;
    for (int i = 0; i < 20 && accumulated.find("HELLO_PTY") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        auto rd = pty::pty_read(Json::object({{"session_id", sid}}));
        if (rd.is_ok()) accumulated.append(rd.ok->content);
    }
    ASSERT_CONTAINS(accumulated, "HELLO_PTY");

    auto ls = pty::pty_list(Json::object());
    ASSERT_TRUE(ls.is_ok());
    auto cl = pty::pty_close(Json::object({{"session_id", sid}}));
    ASSERT_TRUE(cl.is_ok());
    pty::kill_all_pty_sessions();
}

MARMEL_TEST(sandbox_contract_sbpl_and_live_forked_enforcement) {
    // Fail-closed decision matrix
    pty::SandboxInputs in;
    in.backend_supported = true;
    in.test_harness_exe = false;
    in.resolved_exe = "/usr/local/bin/marmel";
    in.opt_out = pty::OptOut::none();
    auto dec = pty::should_apply_sandbox(in);
    ASSERT_EQ(dec.kind, pty::SandboxDecisionKind::Apply);

    in.opt_out = pty::OptOut::make_explicit("1");
    auto dec_optout = pty::should_apply_sandbox(in);
    ASSERT_EQ(dec_optout.kind, pty::SandboxDecisionKind::Skip);

    // Fail-closed attempt mapping
    ASSERT_FALSE(sandbox::sandbox_outcome(sandbox::SandboxAttempt{sandbox::SandboxAttemptKind::FullyEnforced, "", ""}).has_value());
    ASSERT_TRUE(sandbox::sandbox_outcome(sandbox::SandboxAttempt{sandbox::SandboxAttemptKind::NotEnforced, "", "old kernel"}).has_value());
    ASSERT_TRUE(sandbox::sandbox_outcome(sandbox::SandboxAttempt{sandbox::SandboxAttemptKind::Unavailable, "", "missing"}).has_value());

    // SBPL profile generation (cross-platform!)
    sbpl::SbplEnv env;
    env.home = "/Users/tester";
    env.tmpdir = "/tmp";
    env.path_env = "/usr/bin:/bin";
    std::string profile = sbpl::render_profile_with_env("/Users/tester/proj", {"/opt/sdk"}, env);
    ASSERT_CONTAINS(profile, "(version 1)");
    ASSERT_CONTAINS(profile, "(deny default)");
    ASSERT_CONTAINS(profile, "/Users/tester/proj");
    ASSERT_CONTAINS(profile, "/opt/sdk");
    ASSERT_CONTAINS(profile, ".ssh");
    ASSERT_CONTAINS(profile, ".gnupg");

    // Live OS sandbox test in an isolated forked child so parent process remains unconfined.
    // Note: /tmp and /var/tmp are intentionally writable under the shared sandbox policy,
    // so test write-denial against a path outside both workspace and /tmp (under current build dir).
    TempDir ws("marmel_sbx_ws");
    const std::filesystem::path outside_probe =
        std::filesystem::current_path() /
        (".marmel_sbx_denied_probe_" + std::to_string(static_cast<unsigned long>(::getpid())));
    std::error_code rm_ec;
    std::filesystem::remove(outside_probe, rm_ec);

    pid_t pid = ::fork();
    if (pid == 0) {
        auto err = sandbox::apply_sandbox(ws.path());
        if (err.has_value()) {
            // Kernel in container might lack Landlock LSM (e.g. Unavailable) — exit 42 to mark skipped
            if (err->kind == sandbox::SandboxErrorKind::Unavailable) _exit(42);
            _exit(99);
        }
        // Inside workspace MUST be writable
        {
            std::ofstream ok_f(ws.path() / "allowed.txt");
            if (!ok_f) _exit(10);
            ok_f << "ok";
        }
        // Outside workspace (and outside /tmp) MUST be denied
        {
            std::ofstream bad_f(outside_probe);
            if (bad_f.good()) _exit(20);
        }
        _exit(0);
    }
    ASSERT_TRUE(pid > 0);
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    std::filesystem::remove(outside_probe, rm_ec);
    ASSERT_TRUE(WIFEXITED(status));
    int code = WEXITSTATUS(status);
    // 0 = full kernel enforcement verified; 42 = host container kernel lacks LSM support
    ASSERT_TRUE(code == 0 || code == 42);
}

MARMEL_TEST_MAIN()

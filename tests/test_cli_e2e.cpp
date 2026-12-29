// SPDX-License-Identifier: AGPL-3.0-only
// End-to-end subprocess integration tests invoking the compiled `marmel` and
// `zim-search` binaries: CLI flag validation, exact exit codes (0/2/3/73),
// corrupt-bundle non-mutation, raw-mode tool execution over MockHttpServer,
// session commit + --resume continuation, and live stdio JSON-RPC 2.0 MCP.

#include "common/mock_http_server.hpp"
#include "common/test_harness.hpp"
#include "common/test_scratch.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "marmel/harness/fs.hpp"
#include "marmel/json.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/session/session.hpp"

#ifdef MARMEL_HAVE_ZIM_SEARCH
#include "zim_search/zim_search.hpp"
#endif

using namespace marmel;
using namespace marmel::test;

namespace {

struct SubprocessResult {
    int exit_code = -1;
    bool signaled = false;
    int term_sig = 0;
    std::string stdout_text;
    std::string stderr_text;
};

SubprocessResult run_subprocess(const std::string& exe,
                                const std::vector<std::string>& args,
                                const std::filesystem::path& cwd,
                                const std::string& stdin_data = {},
                                const std::map<std::string, std::string>& env_overrides = {}) {
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    ASSERT_EQ(::pipe(in_pipe), 0);
    ASSERT_EQ(::pipe(out_pipe), 0);
    ASSERT_EQ(::pipe(err_pipe), 0);

    const pid_t pid = ::fork();
    ASSERT_TRUE(pid >= 0);

    if (pid == 0) {
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);

        if (!cwd.empty()) {
            if (::chdir(cwd.c_str()) != 0) {
                ::_exit(126);
            }
        }
        for (const auto& [k, v] : env_overrides) {
            ::setenv(k.c_str(), v.c_str(), 1);
        }

        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        std::string exe_copy = exe;
        argv.push_back(exe_copy.data());
        std::vector<std::string> arg_copies = args;
        for (auto& a : arg_copies) {
            argv.push_back(a.data());
        }
        argv.push_back(nullptr);

        ::execv(exe.c_str(), argv.data());
        ::_exit(127);
    }

    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);

    if (!stdin_data.empty()) {
        std::size_t off = 0;
        while (off < stdin_data.size()) {
            const ssize_t w = ::write(in_pipe[1], stdin_data.data() + off, stdin_data.size() - off);
            if (w > 0) {
                off += static_cast<std::size_t>(w);
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
    }
    ::close(in_pipe[1]);

    // Read stdout and stderr concurrently via poll to prevent pipe deadlock.
    SubprocessResult res;
    ::fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    ::fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);
    bool out_open = true;
    bool err_open = true;
    while (out_open || err_open) {
        struct pollfd pfds[2];
        int nfds = 0;
        int out_idx = -1;
        int err_idx = -1;
        if (out_open) {
            out_idx = nfds;
            pfds[nfds++] = {out_pipe[0], POLLIN | POLLHUP | POLLERR, 0};
        }
        if (err_open) {
            err_idx = nfds;
            pfds[nfds++] = {err_pipe[0], POLLIN | POLLHUP | POLLERR, 0};
        }
        const int pr = ::poll(pfds, static_cast<nfds_t>(nfds), 5000);
        if (pr <= 0) {
            if (pr < 0 && errno == EINTR) continue;
            break;
        }
        auto drain_fd = [](int fd, std::string& dst, bool& open_flag) {
            char buf[4096];
            for (;;) {
                const ssize_t n = ::read(fd, buf, sizeof(buf));
                if (n > 0) {
                    dst.append(buf, static_cast<std::size_t>(n));
                } else if (n == 0) {
                    open_flag = false;
                    break;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                } else if (errno == EINTR) {
                    continue;
                } else {
                    open_flag = false;
                    break;
                }
            }
        };
        if (out_idx >= 0 && pfds[out_idx].revents != 0) {
            drain_fd(out_pipe[0], res.stdout_text, out_open);
        }
        if (err_idx >= 0 && pfds[err_idx].revents != 0) {
            drain_fd(err_pipe[0], res.stderr_text, err_open);
        }
    }
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status)) {
        res.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        res.signaled = true;
        res.term_sig = WTERMSIG(status);
        res.exit_code = 128 + res.term_sig;
    }
    return res;
}

std::string read_file_bytes(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

} // namespace

MARMEL_TEST(cli_help_version_and_flag_validation) {
    TempDir ws("cli_flags");
    const std::string bin = MARMEL_BINARY_PATH;

    // --help exits 0 and documents key flags
    auto help = run_subprocess(bin, {"--help"}, ws.path());
    ASSERT_EQ(help.exit_code, 0);
    ASSERT_CONTAINS(help.stdout_text, "--resume");
    ASSERT_CONTAINS(help.stdout_text, "--fresh");
    ASSERT_CONTAINS(help.stdout_text, "--raw");
    ASSERT_CONTAINS(help.stdout_text, "--sandbox");
    ASSERT_CONTAINS(help.stdout_text, "--keep-session");

    // --version exits 0
    auto ver = run_subprocess(bin, {"--version"}, ws.path());
    ASSERT_EQ(ver.exit_code, 0);
    ASSERT_CONTAINS(ver.stdout_text, "marmel ");

    // --resume + --fresh are mutually exclusive -> exit code 2
    auto clash = run_subprocess(bin, {"--resume", "--fresh"}, ws.path());
    ASSERT_EQ(clash.exit_code, 2);
    ASSERT_CONTAINS(clash.stderr_text, "mutually exclusive");

    // --resume with MARMEL_SESSION_DISABLE=1 -> exit code 2
    auto disabled = run_subprocess(
        bin, {"--resume", "--raw"}, ws.path(), {}, {{"MARMEL_SESSION_DISABLE", "1"}});
    ASSERT_EQ(disabled.exit_code, 2);
    ASSERT_CONTAINS(disabled.stderr_text, "session capture is disabled");

    // Missing value for --model -> exit code 2
    auto missing_val = run_subprocess(bin, {"--model"}, ws.path());
    ASSERT_EQ(missing_val.exit_code, 2);
    ASSERT_CONTAINS(missing_val.stderr_text, "--model requires");
}

MARMEL_TEST(cli_resume_corrupt_bundle_exits_3_without_mutating_bundle) {
    TempDir ws("cli_corrupt_resume");
    const std::string bin = MARMEL_BINARY_PATH;

    const auto bundle = ws.path() / ".marmel" / "session";
    std::filesystem::create_directories(bundle);
    const std::string corrupt_manifest = "{not-valid-json-at-all!!!";
    ASSERT_TRUE(harness::fs::write_file_atomic(bundle / "manifest.json", corrupt_manifest));

    auto res = run_subprocess(
        bin, {"--raw", "--resume", "--url", "http://127.0.0.1:9/v1"}, ws.path());
    ASSERT_EQ(res.exit_code, session::EXIT_RESTORE_REFUSED);
    ASSERT_EQ(res.exit_code, 3);
    ASSERT_CONTAINS(res.stderr_text, "was NOT modified");

    // Crucial fail-closed invariant: corrupt bundle MUST NOT be altered or deleted.
    ASSERT_EQ(read_file_bytes(bundle / "manifest.json"), corrupt_manifest);
}

MARMEL_TEST(cli_raw_mode_e2e_tool_execution_and_resume_continuation) {
    TempDir ws("cli_raw_e2e");
    const std::string bin = MARMEL_BINARY_PATH;

    // Create a sample file and spacious context config so compaction does not evict turn 1.
    ASSERT_TRUE(harness::fs::write_file_atomic(ws.path() / "hello.txt", "MARMEL_FILE_TOKEN_99\n"));
    const auto cfg_path = ws.path() / "test_marmel.toml";
    ASSERT_TRUE(harness::fs::write_file_atomic(cfg_path, "max_context_tokens = 65536\n"));

    std::atomic<int> call_num{0};
    std::string second_run_prompt_seen;
    MockHttpServer srv([&](const HttpRequest& req) -> HttpResponse {
        const int n = ++call_num;
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        if (n == 1) {
            r.stream_chunks = {make_sse_tool_call_response(
                "call_read_1", "read_file", R"({"path":"hello.txt"})")};
        } else if (n == 2) {
            // Confirm tool output made it into the follow-up request
            if (req.body.find("MARMEL_FILE_TOKEN_99") != std::string::npos) {
                r.stream_chunks = {make_sse_chat_response("Verified hello.txt contains MARMEL_FILE_TOKEN_99.")};
            } else {
                r.stream_chunks = {make_sse_chat_response("ERROR: missing token in tool output")};
            }
        } else {
            second_run_prompt_seen = req.body;
            r.stream_chunks = {make_sse_chat_response("Resumed session cleanly!")};
        }
        return r;
    });

    // Run 1: --raw --fresh --keep-session commits a valid durable session bundle
    auto run1 = run_subprocess(
        bin,
        {"--raw", "--fresh", "--keep-session", "--no-sandbox",
         "--config", cfg_path.string(),
         "--url", srv.v1_url(), "--model", "e2e-cli-model",
         "Inspect hello.txt and report its token"},
        ws.path());
    ASSERT_EQ(run1.exit_code, 0);
    ASSERT_CONTAINS(run1.stdout_text, "Verified hello.txt contains MARMEL_FILE_TOKEN_99.");
    ASSERT_TRUE(std::filesystem::exists(ws.path() / ".marmel" / "session" / "manifest.json"));
    ASSERT_TRUE(std::filesystem::exists(ws.path() / ".marmel" / "session" / "manager.json"));

    // Run 2: --raw --resume loads the committed bundle and sends the restored history + follow-up
    auto run2 = run_subprocess(
        bin,
        {"--raw", "--resume", "--keep-session", "--no-sandbox",
         "--config", cfg_path.string(),
         "--url", srv.v1_url(), "--model", "e2e-cli-model",
         "Continue after restart"},
        ws.path());
    ASSERT_EQ(run2.exit_code, 0);
    ASSERT_CONTAINS(run2.stdout_text, "Resumed session cleanly!");
    ASSERT_CONTAINS(second_run_prompt_seen, "MARMEL_FILE_TOKEN_99");
    ASSERT_CONTAINS(second_run_prompt_seen, "Continue after restart");
}

MARMEL_TEST(cli_production_binary_delegates_to_live_specialist_without_live_test_env) {
    TempDir ws("cli_prod_delegate");
    const std::string bin = MARMEL_BINARY_PATH;
    const auto cfg_path = ws.path() / "prod.toml";
    ASSERT_TRUE(harness::fs::write_file_atomic(
        cfg_path,
        "max_context_tokens = 65536\n"
        "[orchestration.specialists.coder]\n"
        "enable_validator = true\n"));

    std::atomic<int> mgr_calls{0};
    std::atomic<int> coder_calls{0};
    std::atomic<int> validator_calls{0};
    std::atomic<int> architect_calls{0};

    MockHttpServer srv([&](const HttpRequest& req) -> HttpResponse {
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";

        // Identify PromptArchitect, Validator, Specialist Coder, or Manager by payload
        if (req.body.find("Incoming Delegation Request") != std::string::npos) {
            ++architect_calls;
            const std::string bp_json =
                "{\"role_name\":\"prod_coder\",\"reasoning\":\"Need write_file\",\"selected_skills\":[\"clean_code\"],"
                "\"allowed_tools\":[\"write_file\",\"read_file\",\"rebirth\"],"
                "\"system_prompt\":\"You are a live production coder specialist.\"}";
            r.stream_chunks = {make_sse_chat_response(bp_json, "", "stop")};
            return r;
        }
        if (req.body.find("\"leave_verdict\"") != std::string::npos) {
            ++validator_calls;
            r.stream_chunks = {make_sse_tool_call_response(
                "call_val_1", "leave_verdict",
                R"({"verdict":"APPROVED","comments":"Verified from_prod_coder.txt"})")};
            return r;
        }
        if (req.body.find("live production coder specialist") != std::string::npos) {
            const int cn = ++coder_calls;
            if (cn == 1) {
                r.stream_chunks = {make_sse_tool_call_response(
                    "call_coder_w", "write_file",
                    R"({"path":"from_prod_coder.txt","content":"LIVE_PROD_SPECIALIST_OK\n"})")};
            } else {
                r.stream_chunks = {make_sse_chat_response(
                    "Wrote from_prod_coder.txt cleanly.\nMISSION COMPLETE [t-prod]", "", "stop")};
            }
            return r;
        }

        // Manager turns
        const int mn = ++mgr_calls;
        if (mn == 1) {
            r.stream_chunks = {make_sse_tool_call_response(
                "call_del_1", "delegate_task",
                R"({"agent_name":"coder","task_id":"t-prod","prompt":"Write LIVE_PROD_SPECIALIST_OK to from_prod_coder.txt"})")};
        } else {
            r.stream_chunks = {make_sse_chat_response(
                "Delegated production coder finished cleanly.", "", "stop")};
        }
        return r;
    });

    // Explicitly run WITHOUT MARMEL_LIVE_TEST in environment!
    auto run = run_subprocess(
        bin,
        {"--raw", "--fresh", "--no-sandbox",
         "--config", cfg_path.string(),
         "--url", srv.v1_url(), "--model", "prod-model",
         "Delegate writing from_prod_coder.txt to coder"},
        ws.path());
    ASSERT_EQ(run.exit_code, 0);
    ASSERT_TRUE(architect_calls.load() >= 1);
    ASSERT_EQ(coder_calls.load(), 2);
    ASSERT_EQ(validator_calls.load(), 1);
    ASSERT_EQ(mgr_calls.load(), 2);
    ASSERT_CONTAINS(run.stdout_text, "Delegated production coder finished cleanly.");
    ASSERT_EQ(read_file_bytes(ws.path() / "from_prod_coder.txt"), "LIVE_PROD_SPECIALIST_OK\n");
}

MARMEL_TEST(cli_internal_sandbox_reentry_contract) {
    TempDir ws("cli_sbx_reentry");
    const std::string bin = MARMEL_BINARY_PATH;

    // Explicit opt-out env prints warning to stderr and runs command cleanly
    auto optout = run_subprocess(
        bin,
        {"--internal-sandbox-exec", ws.path().string(), "echo SANDBOX_OPTOUT_OK"},
        ws.path(),
        {},
        {{"MARMEL_ALLOW_UNSANDBOXED", "1"}});
    ASSERT_EQ(optout.exit_code, 0);
    ASSERT_CONTAINS(optout.stdout_text, "SANDBOX_OPTOUT_OK");

    // Without opt-out, either kernel enforces sandbox (exit 0 + SANDBOX_LIVE_OK)
    // OR kernel lacks LSM support and fails closed with EX_CANTCREAT (73).
    auto live = run_subprocess(
        bin,
        {"--internal-sandbox-exec", ws.path().string(), "echo SANDBOX_LIVE_OK"},
        ws.path());
    ASSERT_TRUE(live.exit_code == 0 || live.exit_code == 73);
    if (live.exit_code == 0) {
        ASSERT_CONTAINS(live.stdout_text, "SANDBOX_LIVE_OK");
    }
}

#ifdef MARMEL_HAVE_ZIM_SEARCH
MARMEL_TEST(cli_zim_search_subcommands_and_live_stdio_mcp_roundtrip) {
    TempDir tmp("cli_zim_e2e");
    const auto zim_dir = tmp.path() / "zims";
    const auto idx_dir = tmp.path() / "idx";
    std::filesystem::create_directories(zim_dir);
    std::filesystem::create_directories(idx_dir);

    zim_search::ZimWriteOptions opts;
    opts.compression = "zstd";
    opts.main_page = "A/Rust_and_Cpp";
    opts.metadata = {
        {"Title", "Systems Compendium"},
        {"Creator", "marmel-cpp"},
        {"Language", "eng"},
    };
    std::vector<zim_search::ZimWriteEntry> entries = {
        {
            'C',
            "A/Rust_and_Cpp",
            "Systems Programming",
            "text/html",
            "<html><head><title>Systems Programming</title></head><body>"
            "<h1>Systems Programming</h1>"
            "<p>Zero-cost abstractions, RAII destructors, deterministic memory layouts, "
            "strong static typing, and explicit ownership semantics allow modern C++20 and Rust "
            "programs to achieve predictable latency without garbage collection pauses.</p>"
            "</body></html>",
            std::nullopt,
        },
        {
            'C',
            "A/OpenZIM_Spec",
            "OpenZIM Specification",
            "text/html",
            "<html><head><title>OpenZIM Specification</title></head><body>"
            "<h1>OpenZIM</h1>"
            "<p>ZIM version 6 stores compressed clusters with LZMA2 and Zstandard, "
            "using sorted URL and title pointer lists for binary-search lookups across "
            "millions of offline encyclopedia articles without decompression overhead.</p>"
            "</body></html>",
            std::nullopt,
        },
    };
    zim_search::ZimWriter::write(zim_dir / "systems.zim", entries, opts);

    const std::string zbin = ZIM_SEARCH_BINARY_PATH;

    // 1. --help & --version
    auto help = run_subprocess(zbin, {"--help"}, tmp.path());
    ASSERT_EQ(help.exit_code, 0);
    ASSERT_CONTAINS(help.stdout_text, "mcp");
    ASSERT_CONTAINS(help.stdout_text, "serve");

    // 2. index (default BM25-only)
    auto idx_res = run_subprocess(
        zbin, {"index", "--index-dir", idx_dir.string(), zim_dir.string()}, tmp.path());
    ASSERT_EQ(idx_res.exit_code, 0);

    // 3. search via CLI
    auto search_res = run_subprocess(
        zbin,
        {"search", "--path", zim_dir.string(), "--index-dir", idx_dir.string(),
         "RAII destructors"},
        tmp.path());
    ASSERT_EQ(search_res.exit_code, 0);
    ASSERT_CONTAINS(search_res.stdout_text, "Systems Programming");

    // 4. read via CLI
    auto read_res = run_subprocess(
        zbin,
        {"read", "--path", zim_dir.string(), "A/OpenZIM_Spec"},
        tmp.path());
    ASSERT_EQ(read_res.exit_code, 0);
    ASSERT_CONTAINS(read_res.stdout_text, "Zstandard");

    // 5. Live stdio JSON-RPC 2.0 MCP server session!
    const std::string mcp_stdin =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},\"clientInfo\":{\"name\":\"test\",\"version\":\"1.0\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"list_archives\",\"arguments\":{}}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"search\",\"arguments\":{\"query\":\"LZMA2 Zstandard\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"read_article\",\"arguments\":{\"archive\":\"systems\",\"url\":\"A/Rust_and_Cpp\"}}}\n";

    auto mcp_res = run_subprocess(
        zbin,
        {"mcp", "--zim-dir", zim_dir.string(), "--index-dir", idx_dir.string()},
        tmp.path(),
        mcp_stdin);
    ASSERT_EQ(mcp_res.exit_code, 0);

    // Parse every NDJSON response line returned on stdout
    std::vector<Json> replies;
    std::istringstream iss(mcp_res.stdout_text);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        replies.push_back(Json::parse(line));
    }
    ASSERT_EQ(replies.size(), 5U);
    ASSERT_EQ(replies[0]["id"].as_u64(), 1ULL);
    ASSERT_TRUE(replies[0]["result"].is_object());
    ASSERT_EQ(replies[1]["id"].as_u64(), 2ULL);
    ASSERT_TRUE(replies[1]["result"]["tools"].is_array());
    ASSERT_TRUE(replies[1]["result"]["tools"].as_array().size() >= 3U);

    ASSERT_EQ(replies[2]["id"].as_u64(), 3ULL);
    ASSERT_CONTAINS(replies[2]["result"]["content"].at(0).at("text").as_string(), "systems");

    ASSERT_EQ(replies[3]["id"].as_u64(), 4ULL);
    ASSERT_CONTAINS(replies[3]["result"]["content"].at(0).at("text").as_string(), "OpenZIM");

    ASSERT_EQ(replies[4]["id"].as_u64(), 5ULL);
    ASSERT_CONTAINS(replies[4]["result"]["content"].at(0).at("text").as_string(), "Zero-cost abstractions");
}
#endif

MARMEL_TEST_MAIN()

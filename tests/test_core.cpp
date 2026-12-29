// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive unit & integration tests for all core modules:
// json, toml, regex_util, async_util, text_util, task_id, tool_names,
// plan_parse, markers, tool_args, types, config, prompts, and debug_log.

#include "common/test_harness.hpp"
#include "common/test_scratch.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <thread>

#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/debug_log.hpp"
#include "marmel/harness/workspace.hpp"
#include "marmel/json.hpp"
#include "marmel/markers.hpp"
#include "marmel/plan_parse.hpp"
#include "marmel/prompts.hpp"
#include "marmel/regex_util.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/toml.hpp"
#include "marmel/tool_args.hpp"
#include "marmel/tool_names.hpp"
#include "marmel/types.hpp"

using namespace marmel;
using namespace marmel::test;

MARMEL_TEST(json_roundtrip_types_and_unicode) {
    // Signed, unsigned, double, bool, null, escapes, UTF-16 surrogate pair (U+1F680 rocket)
    std::string raw = R"({
        "null_v": null,
        "bool_t": true,
        "bool_f": false,
        "neg": -42,
        "big_u64": 18446744073709551615,
        "dbl": 3.5,
        "flt_int": 5.0,
        "str": "hello\n\t\"\\\u0041\uD83D\uDE80",
        "arr": [1, "two", {"k": "v"}]
    })";
    Json j = Json::parse(raw);
    ASSERT_TRUE(j.is_object());
    ASSERT_TRUE(j["null_v"].is_null());
    ASSERT_EQ(j["bool_t"].as_bool(), true);
    ASSERT_EQ(j["bool_f"].as_bool(), false);
    ASSERT_EQ(j["neg"].as_i64(), -42);
    ASSERT_FALSE(j["neg"].as_u64_opt().has_value());
    ASSERT_EQ(j["big_u64"].as_u64(), 18446744073709551615ULL);
    ASSERT_FALSE(j["big_u64"].as_i64_opt().has_value());
    ASSERT_FALSE(j["flt_int"].as_u64_opt().has_value()); // serde_json semantics
    ASSERT_FALSE(j["flt_int"].as_i64_opt().has_value());
    ASSERT_EQ(j["flt_int"].as_double(), 5.0);
    ASSERT_CONTAINS(j["str"].as_string(), "hello\n\t\"\\A");
    ASSERT_CONTAINS(j["str"].as_string(), "\xF0\x9F\x9A\x80"); // UTF-8 rocket

    // Deep copy isolation
    Json copy = j;
    copy["neg"] = 999;
    ASSERT_EQ(j["neg"].as_i64(), -42);

    // Pretty dump round-trip
    std::string pretty = j.dump_pretty(2);
    Json reparsed = Json::parse(pretty);
    ASSERT_EQ(reparsed, j);

    // Strict rejections
    ASSERT_THROWS(Json::parse("{\"a\": 01}"), JsonParseError);
    ASSERT_THROWS(Json::parse("[1, 2,]"), JsonParseError);
    ASSERT_THROWS(Json::parse("\"\\uD800\""), JsonParseError);
    ASSERT_THROWS(Json::parse("true false"), JsonParseError);
}

MARMEL_TEST(toml_v1_tables_quoted_keys_and_arrays) {
    std::string doc = R"(
# Top-level config
backend_url = "http://localhost:8000/v1"
max_context_tokens = 32_768
hex_val = 0x1A
bin_val = 0b1010
temperature = 0.7
preserve_thinking = true

multiline = """
line 1
line 2"""

literal_path = 'C:\Users\marmel'

[orchestration.concurrency]
max_sessions = 4
"http://127.0.0.1:8080/v1" = 2

[mcp.kiwix]
command = "zim-search"
args = ["mcp", "--dir", "/data/zim"]
env = { RUST_LOG = "info", MODE = "fast" }

[[backends]]
url = "http://a:8000/v1"

[[backends]]
url = "http://b:8000/v1"
)";

    Json parsed = toml::parse(doc);
    ASSERT_EQ(parsed["backend_url"].as_string(), "http://localhost:8000/v1");
    ASSERT_EQ(parsed["max_context_tokens"].as_u64(), 32768ULL);
    ASSERT_EQ(parsed["hex_val"].as_u64(), 26ULL);
    ASSERT_EQ(parsed["bin_val"].as_u64(), 10ULL);
    ASSERT_EQ(parsed["multiline"].as_string(), "line 1\nline 2");
    ASSERT_EQ(parsed["literal_path"].as_string(), R"(C:\Users\marmel)");
    ASSERT_EQ(parsed["orchestration"]["concurrency"]["max_sessions"].as_u64(), 4ULL);
    ASSERT_EQ(parsed["orchestration"]["concurrency"]["http://127.0.0.1:8080/v1"].as_u64(), 2ULL);
    ASSERT_EQ(parsed["mcp"]["kiwix"]["env"]["MODE"].as_string(), "fast");
    ASSERT_EQ(parsed["backends"].as_array().size(), 2U);
    ASSERT_EQ(parsed["backends"].at(1).at("url").as_string(), "http://b:8000/v1");

    // Duplicate key rejected
    ASSERT_THROWS(toml::parse("a = 1\na = 2\n"), toml::TomlParseError);
    // Duplicate table rejected
    ASSERT_THROWS(toml::parse("[t]\na = 1\n[t]\nb = 2\n"), toml::TomlParseError);
}

MARMEL_TEST(regex_pcre2_rust_compat_and_captures) {
    regex::Regex re(R"((?i)(?<word>[a-z]+)-(\d+))");
    auto caps = re.captures("prefix Foo-123 suffix");
    ASSERT_TRUE(caps.has_value());
    ASSERT_EQ(caps->get(0)->text, "Foo-123");
    ASSERT_EQ(caps->name("word")->text, "Foo");
    ASSERT_EQ(caps->get(2)->text, "123");

    // Matches Rust regex crate interpolation: `${2}_` disambiguates `$2` before `_`
    auto [replaced, count] = re.replace_all_counted("Foo-1 Bar-22", "${word}_${2}_$$");
    ASSERT_EQ(count, 2U);
    ASSERT_EQ(replaced, "Foo_1_$ Bar_22_$");

    std::string err;
    ASSERT_FALSE(regex::Regex::compile("[unclosed", &err).has_value());
    ASSERT_FALSE(err.empty());
    ASSERT_EQ(regex::Regex::escape("a.b+c?"), R"(a\.b\+c\?)");
}

MARMEL_TEST(async_cancel_cascade_semaphore_and_broadcast) {
    async::CancelToken root;
    async::CancelToken child = root.child_token();
    async::CancelToken grandchild = child.child_token();

    std::atomic<int> cb_count{0};
    grandchild.on_cancel([&] { ++cb_count; });

    ASSERT_FALSE(grandchild.is_cancelled());
    root.cancel();
    ASSERT_TRUE(root.is_cancelled());
    ASSERT_TRUE(child.is_cancelled());
    ASSERT_TRUE(grandchild.is_cancelled());
    ASSERT_EQ(cb_count.load(), 1);

    // Late callback fires immediately
    grandchild.on_cancel([&] { ++cb_count; });
    ASSERT_EQ(cb_count.load(), 2);

    // Semaphore
    async::Semaphore sem(1);
    ASSERT_TRUE(sem.try_acquire());
    ASSERT_FALSE(sem.try_acquire());
    ASSERT_FALSE(sem.acquire(std::chrono::milliseconds(15), nullptr));
    sem.release();
    ASSERT_TRUE(sem.try_acquire());

    // Broadcast
    async::BroadcastChannel<int> bus(4);
    auto r1 = bus.subscribe();
    auto r2 = bus.subscribe();
    ASSERT_EQ(bus.send(7), 2U);
    ASSERT_EQ(bus.send(9), 2U);
    ASSERT_EQ(r1.drain(), (std::vector<int>{7, 9}));
    ASSERT_EQ(r2.try_recv().value_or(0), 7);

    // UUIDv4 format
    std::string u1 = async::generate_uuid_v4();
    std::string u2 = async::generate_uuid_v4();
    ASSERT_EQ(u1.size(), 36U);
    ASSERT_NE(u1, u2);
    ASSERT_EQ(u1[14], '4');
}

MARMEL_TEST(text_util_utf8_boundaries_and_width) {
    std::string s = "Hi \xE4\xB8\x96\xE7\x95\x8C!"; // "Hi 世界!"
    ASSERT_TRUE(text_util::is_valid_utf8(s));
    ASSERT_EQ(text_util::utf8_char_count(s), 6U);
    ASSERT_EQ(text_util::display_width(s), 8U); // H(1) i(1) ' '(1) 世(2) 界(2) !(1)
    ASSERT_TRUE(text_util::is_char_boundary(s, 3));
    ASSERT_FALSE(text_util::is_char_boundary(s, 4));
    ASSERT_EQ(text_util::floor_char_boundary(s, 5), 3U);
    ASSERT_EQ(text_util::truncate_chars(s, 4), "Hi \xE4\xB8\x96");
    ASSERT_EQ(text_util::truncate_with_ellipsis("abcdefghij", 7), "abcd...");
    ASSERT_EQ(text_util::truncate_display_width(s, 5), "Hi \xE4\xB8\x96");
}

MARMEL_TEST(task_id_normalization_and_validation) {
    ASSERT_EQ(task_id::normalize_task_id_ref("  [t-001]  "), "t-001");
    ASSERT_EQ(task_id::normalize_task_id_ref("(\"task_42\")"), "task_42");
    ASSERT_FALSE(task_id::normalize_task_id("   []  ").has_value());

    ASSERT_TRUE(task_id::validate_task_id("t-001").is_ok());
    ASSERT_TRUE(task_id::validate_task_id("phase1.step_2").is_ok());

    ASSERT_EQ(task_id::validate_task_id("").err->kind, task_id::TaskIdErrorKind::Empty);
    ASSERT_EQ(task_id::validate_task_id(std::string(65, 'a')).err->kind, task_id::TaskIdErrorKind::TooLong);
    ASSERT_EQ(task_id::validate_task_id("../escape").err->kind, task_id::TaskIdErrorKind::DotDotSegment);
    ASSERT_EQ(task_id::validate_task_id("dir/escape").err->kind, task_id::TaskIdErrorKind::PathSeparator);
    ASSERT_EQ(task_id::validate_task_id("a..b").err->kind, task_id::TaskIdErrorKind::DotDotSegment);
    ASSERT_EQ(task_id::validate_task_id(".hidden").err->kind, task_id::TaskIdErrorKind::LeadingDot);
    ASSERT_EQ(task_id::validate_task_id("trail.").err->kind, task_id::TaskIdErrorKind::TrailingDot);
    ASSERT_EQ(task_id::validate_task_id("has space").err->kind, task_id::TaskIdErrorKind::Whitespace);
}

MARMEL_TEST(tool_names_aliases_and_canonical_spellings) {
    ASSERT_EQ(tool_names::canonical_tool_spelling("bash"), tool_names::TERMINAL_RUN_COMMAND);
    ASSERT_EQ(tool_names::canonical_tool_spelling("edit_file"), tool_names::TERMINAL_REPLACE);
    ASSERT_EQ(tool_names::canonical_tool_spelling("find_files"), tool_names::TERMINAL_GLOB);
    ASSERT_EQ(tool_names::canonical_tool_spelling("pty__spawn"), tool_names::TOOL_PTY_SPAWN);
    ASSERT_EQ(tool_names::canonical_tool_spelling("stop_execution"), tool_names::TOOL_PAUSE_EXECUTION);
    ASSERT_TRUE(tool_names::is_sleep_tool_name("sleep"));
    ASSERT_TRUE(tool_names::is_sleep_tool_name("terminal__sleep"));
    ASSERT_TRUE(tool_names::is_sleep_tool_name("wait"));
    ASSERT_FALSE(tool_names::is_sleep_tool_name("read_file"));
}

MARMEL_TEST(plan_parse_tasks_directives_and_check_off) {
    std::string plan = R"(# Execution Plan
- [x] t-001: Audit repository structure (no-validate) (researcher)
- [ ] t-002: Implement parser (validate) (coder)
- [ ] t-003: Run full CI suite
)";
    auto tasks = plan_parse::parse_tasks(plan);
    ASSERT_EQ(tasks.size(), 3U);
    ASSERT_TRUE(tasks[0].is_completed());
    ASSERT_EQ(tasks[0].task_id.value_or(""), "t-001");
    ASSERT_EQ(tasks[0].validation_directive, plan_parse::ValidationDirective::NoValidate);
    ASSERT_TRUE(tasks[1].is_pending());
    ASSERT_EQ(tasks[1].task_id.value_or(""), "t-002");
    ASSERT_EQ(tasks[1].validation_directive, plan_parse::ValidationDirective::Validate);

    auto pending = plan_parse::unchecked_task_ids(plan);
    ASSERT_EQ(pending.size(), 2U);
    ASSERT_EQ(pending[0], "t-002");
    ASSERT_EQ(pending[1], "t-003");

    auto [updated, changed] = plan_parse::check_off_content(plan, "t-002");
    ASSERT_TRUE(changed);
    ASSERT_TRUE(plan_parse::is_checked_task(updated, "t-002"));
    ASSERT_TRUE(plan_parse::is_pending_task(updated, "t-003"));
}

MARMEL_TEST(markers_precedence_and_revocation) {
    auto c = markers::MissionMarker::parse("All done!\nMISSION COMPLETE [t-002]");
    ASSERT_TRUE(c.has_value());
    ASSERT_TRUE(c->is_complete());
    ASSERT_EQ(c->task_id.value_or(""), "t-002");

    auto f = markers::MissionMarker::parse("MISSION COMPLETE\nFAILED: unit test failed");
    ASSERT_TRUE(f.has_value());
    ASSERT_TRUE(f->is_failure());
    ASSERT_EQ(f->kind, markers::MissionMarkerKind::Failed);

    auto r = markers::MissionMarker::parse("MISSION COMPLETE\nREPLAN REQUIRED: missing dependency");
    ASSERT_TRUE(r.has_value());
    ASSERT_EQ(r->kind, markers::MissionMarkerKind::Replan);

    std::string revoked = markers::revoke_completion("Summary.\nMISSION COMPLETE [t-002]");
    ASSERT_FALSE(markers::has_complete_marker(revoked));
    ASSERT_TRUE(markers::has_revocation_marker(revoked));
}

MARMEL_TEST(tool_args_previews_and_sleep_clamping) {
    ASSERT_EQ(tool_args::sleep_duration_secs(Json::object()), tool_args::SLEEP_DEFAULT_SECS);
    ASSERT_EQ(tool_args::sleep_duration_secs(Json::object({{"seconds", 0}})), tool_args::SLEEP_MIN_SECS);
    ASSERT_EQ(tool_args::sleep_duration_secs(Json::object({{"seconds", 9999}})), tool_args::SLEEP_MAX_SECS);
    ASSERT_EQ(tool_args::sleep_duration_secs(Json::object({{"seconds", 42}})), 42ULL);

    std::string p = tool_args::preview_tool_call("read_file", Json::object({{"path", "src/main.cpp"}}));
    ASSERT_CONTAINS(p, "read_file");
    ASSERT_CONTAINS(p, "src/main.cpp");
}

MARMEL_TEST(wire_types_tool_definitions_and_sanitization) {
    // Wire Message::Assistant serializes nullopt content as "" per upstream wire.rs
    auto asst = types::Message::assistant(std::nullopt, "thinking",
                                          {types::ToolCall::make("c1", "read_file", R"({"path":"a.txt"})")});
    Json j = asst.to_json();
    ASSERT_EQ(j["role"].as_string(), "assistant");
    ASSERT_TRUE(j["content"].is_string());
    ASSERT_EQ(j["content"].as_string(), "");

    // Sanitize malformed tool arguments
    auto tc = types::ToolCall::make("c2", "run_command", "{ broken json");
    ASSERT_TRUE(tc.is_malformed());
    tc.sanitize_arguments();
    Json sanitized = Json::parse(tc.function.arguments);
    ASSERT_EQ(sanitized["_error"].as_string(), "malformed_arguments");

    auto defs = types::ToolDef::default_tools();
    ASSERT_TRUE(defs.size() >= 15U);
    auto mdefs = types::ToolDef::manager_tools();
    ASSERT_TRUE(mdefs.size() >= 8U);
}

MARMEL_TEST(config_toml_merge_concurrency_and_prompts) {
    config::Config cfg = config::parse_and_merge_toml(config::Config{}, R"(
model = "test-model"
backend_url = "http://127.0.0.1:8080/v1/"
max_context_tokens = 16384
command_timeout_secs = 999
git_workflow_policy = "enforce_worktree"

[orchestration.concurrency]
max_sessions = 4
"http://127.0.0.1:8080/v1" = 2
)");
    ASSERT_EQ(cfg.model, "test-model");
    ASSERT_EQ(cfg.max_context_tokens, 16384U);
    ASSERT_EQ(cfg.git_workflow_policy, config::GitWorkflowPolicy::EnforceWorktree);
    ASSERT_EQ(config::effective_command_timeout_secs(cfg.command_timeout_secs),
              config::MAX_COMMAND_TIMEOUT_SECS);
    auto cap = config::resolve_session_cap(cfg.orchestration.concurrency, cfg.backend_url);
    ASSERT_TRUE(cap.limit.has_value());
    ASSERT_EQ(*cap.limit, 2U);

    // Embedded prompts must be non-empty verbatim upstream prompts
    ASSERT_FALSE(prompts::system_prompt().empty());
    ASSERT_FALSE(prompts::coder_prompt().empty());
    ASSERT_FALSE(prompts::validator_prompt().empty());
    ASSERT_FALSE(prompts::steer_arbitrator_prompt().empty());
    ASSERT_FALSE(prompts::skill_clean_code().empty());

    // Debug log round-trip
    TempDir tmp("marmel_dbg");
    auto log_file = tmp.path() / "debug.log";
    debug_log::init(log_file);
    debug_log::set_enabled(true);
    debug_log::log_custom("TEST", "hello debug");
    debug_log::set_enabled(false);
    std::ifstream ifs(log_file);
    std::string content((std::istreambuf_iterator<char>(ifs)), {});
    ASSERT_CONTAINS(content, "hello debug");
}

MARMEL_TEST(workspace_rotate_log_file_generations_and_threshold) {
    TempDir tmp("marmel_logrot");
    const auto log_path = tmp.path() / "marmel.log";

    // Below threshold: no rotation performed
    {
        std::ofstream ofs(log_path);
        ofs << "small";
    }
    harness::workspace::rotate_log_file(log_path, 64, 3);
    ASSERT_TRUE(std::filesystem::exists(log_path));
    ASSERT_FALSE(std::filesystem::exists(harness::workspace::backup_path(log_path, 1)));

    // Exceed threshold across 4 generations -> .1, .2, .3 kept; .4 never created;
    // active log is rotated and recreated as a fresh 0-byte file.
    for (int gen = 1; gen <= 4; ++gen) {
        std::ofstream ofs(log_path);
        ofs << "generation-" << gen << "-" << std::string(100, 'X');
        ofs.close();
        harness::workspace::rotate_log_file(log_path, 64, 3);
        ASSERT_TRUE(std::filesystem::exists(log_path));
        ASSERT_EQ(std::filesystem::file_size(log_path), 0U);
    }
    ASSERT_TRUE(std::filesystem::exists(harness::workspace::backup_path(log_path, 1)));
    ASSERT_TRUE(std::filesystem::exists(harness::workspace::backup_path(log_path, 2)));
    ASSERT_TRUE(std::filesystem::exists(harness::workspace::backup_path(log_path, 3)));
    ASSERT_FALSE(std::filesystem::exists(harness::workspace::backup_path(log_path, 4)));

    std::ifstream ifs1(harness::workspace::backup_path(log_path, 1));
    std::string latest((std::istreambuf_iterator<char>(ifs1)), {});
    ASSERT_CONTAINS(latest, "generation-4-");

    std::ifstream ifs3(harness::workspace::backup_path(log_path, 3));
    std::string oldest((std::istreambuf_iterator<char>(ifs3)), {});
    ASSERT_CONTAINS(oldest, "generation-2-");
}

MARMEL_TEST_MAIN()

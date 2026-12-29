// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive tests for role-gating across all 6 specialist archetypes +
// Manager, multi-round automated validation & revision loop over MockHttpServer,
// zero-tools-executed specialist gate, leave_verdict pre-dispatch priority,
// 5-consecutive thinking-nudge hard REPLAN, JIT PromptBuilder synthesis +
// validation skip cleanup, marker-gated plan check-off, specialist schema
// charge, and rebirth system-role preservation.

#include "common/mock_http_server.hpp"
#include "common/test_harness.hpp"
#include "common/test_scratch.hpp"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "marmel/agents/catalog.hpp"
#include "marmel/agents/prompt_builder.hpp"
#include "marmel/agents/roles.hpp"
#include "marmel/agents/runner.hpp"
#include "marmel/agents/validation.hpp"
#include "marmel/config.hpp"
#include "marmel/harness/fs.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/harness/monitor.hpp"
#include "marmel/llm/client.hpp"
#include "marmel/llm/stream.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/markers.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/plan_parse.hpp"
#include "marmel/tool_names.hpp"
#include "marmel/ui/session.hpp"

using namespace marmel;
using namespace marmel::agents;
using namespace marmel::harness;
using namespace marmel::test;

MARMEL_TEST(role_gating_matrix_all_specialists_manager_and_blueprints) {
    // Manager: orchestrates & reads, NEVER mutates files directly or calls leave_verdict
    const ToolCaller mgr = ToolCaller::manager();
    ASSERT_TRUE(is_tool_allowed_for_caller("delegate_task", mgr));
    ASSERT_TRUE(is_tool_allowed_for_caller("create_plan", mgr));
    ASSERT_TRUE(is_tool_allowed_for_caller("archive_current_plan", mgr));
    ASSERT_TRUE(is_tool_allowed_for_caller("pause_execution", mgr));
    ASSERT_TRUE(is_tool_allowed_for_caller("pause_subagent", mgr));
    ASSERT_TRUE(is_tool_allowed_for_caller("resume_subagent", mgr));
    ASSERT_TRUE(is_tool_allowed_for_caller("read_file", mgr));
    ASSERT_TRUE(is_tool_allowed_for_caller("glob", mgr));
    ASSERT_TRUE(is_tool_allowed_for_caller("grep_search", mgr));
    ASSERT_FALSE(is_tool_allowed_for_caller("write_file", mgr));
    ASSERT_FALSE(is_tool_allowed_for_caller("replace", mgr));
    ASSERT_FALSE(is_tool_allowed_for_caller("run_command", mgr));
    ASSERT_FALSE(is_tool_allowed_for_caller("leave_verdict", mgr));

    // Coder: reads, writes, runs commands; CANNOT create_plan, archive, leave_verdict, or pty_spawn
    const ToolCaller coder = ToolCaller::for_specialist(Agent::Coder);
    ASSERT_TRUE(is_tool_allowed_for_caller("read_file", coder));
    ASSERT_TRUE(is_tool_allowed_for_caller("write_file", coder));
    ASSERT_TRUE(is_tool_allowed_for_caller("replace", coder));
    ASSERT_TRUE(is_tool_allowed_for_caller("run_command", coder));
    ASSERT_TRUE(is_tool_allowed_for_caller("rebirth", coder));
    ASSERT_FALSE(is_tool_allowed_for_caller("pty_spawn", coder));
    ASSERT_FALSE(is_tool_allowed_for_caller("create_plan", coder));
    ASSERT_FALSE(is_tool_allowed_for_caller("archive_current_plan", coder));
    ASSERT_FALSE(is_tool_allowed_for_caller("leave_verdict", coder));

    // Researcher: inspection + note writing; CANNOT create_plan, leave_verdict, or pty_spawn
    const ToolCaller researcher = ToolCaller::for_specialist(Agent::Researcher);
    ASSERT_TRUE(is_tool_allowed_for_caller("read_file", researcher));
    ASSERT_TRUE(is_tool_allowed_for_caller("grep_search", researcher));
    ASSERT_TRUE(is_tool_allowed_for_caller("glob", researcher));
    ASSERT_TRUE(is_tool_allowed_for_caller("write_file", researcher));
    ASSERT_FALSE(is_tool_allowed_for_caller("pty_spawn", researcher));
    ASSERT_FALSE(is_tool_allowed_for_caller("create_plan", researcher));
    ASSERT_FALSE(is_tool_allowed_for_caller("leave_verdict", researcher));

    // Validator: read + run_command + pty + leave_verdict; CANNOT write_file, replace, or create_plan
    const ToolCaller validator = ToolCaller::for_specialist(Agent::Validator);
    ASSERT_TRUE(is_tool_allowed_for_caller("read_file", validator));
    ASSERT_TRUE(is_tool_allowed_for_caller("grep_search", validator));
    ASSERT_TRUE(is_tool_allowed_for_caller("glob", validator));
    ASSERT_TRUE(is_tool_allowed_for_caller("run_command", validator));
    ASSERT_TRUE(is_tool_allowed_for_caller("pty_spawn", validator));
    ASSERT_TRUE(is_tool_allowed_for_caller("leave_verdict", validator));
    ASSERT_FALSE(is_tool_allowed_for_caller("write_file", validator));
    ASSERT_FALSE(is_tool_allowed_for_caller("replace", validator));
    ASSERT_FALSE(is_tool_allowed_for_caller("create_plan", validator));

    // Planner: read + create_plan; CANNOT write_file or leave_verdict
    const ToolCaller planner = ToolCaller::for_specialist(Agent::Planner);
    ASSERT_TRUE(is_tool_allowed_for_caller("read_file", planner));
    ASSERT_TRUE(is_tool_allowed_for_caller("glob", planner));
    ASSERT_TRUE(is_tool_allowed_for_caller("create_plan", planner));
    ASSERT_FALSE(is_tool_allowed_for_caller("write_file", planner));
    ASSERT_FALSE(is_tool_allowed_for_caller("leave_verdict", planner));

    // Debugger: full inspection + editing + execution + PTY; CANNOT leave_verdict or create_plan
    const ToolCaller debugger = ToolCaller::for_specialist(Agent::Debugger);
    ASSERT_TRUE(is_tool_allowed_for_caller("read_file", debugger));
    ASSERT_TRUE(is_tool_allowed_for_caller("replace", debugger));
    ASSERT_TRUE(is_tool_allowed_for_caller("run_command", debugger));
    ASSERT_TRUE(is_tool_allowed_for_caller("pty_spawn", debugger));
    ASSERT_FALSE(is_tool_allowed_for_caller("leave_verdict", debugger));
    ASSERT_FALSE(is_tool_allowed_for_caller("create_plan", debugger));

    // Custom blueprint whitelist narrows Coder to read_file only; dispatch_specialist enforces Forbidden!
    TempDir ws("role_gate_ws");
    ScopedWorkspaceRoot ws_guard(ws.path());
    const ToolCaller narrow = ToolCaller::for_specialist_with_tools(Agent::Coder, {"read_file"});
    ASSERT_TRUE(is_tool_allowed_for_caller("read_file", narrow));
    ASSERT_FALSE(is_tool_allowed_for_caller("write_file", narrow));

    auto denied = dispatch_specialist(
        ToolInvocation{"write_file", Json::object({{"path", "x.txt"}, {"content", "hi"}})},
        narrow);
    ASSERT_FALSE(denied.is_ok());
    ASSERT_TRUE(denied.err.has_value());
    ASSERT_EQ(denied.err->kind, ToolErrorKind::Forbidden);
    ASSERT_FALSE(std::filesystem::exists(ws.path() / "x.txt"));
}

MARMEL_TEST(prompt_builder_offline_reasoning_roundtrip_and_no_validate_cleanup) {
    TempDir ws("pb_test");
    const auto prompts_dir = ws.path() / ".marmel" / "prompts";
    Catalog catalog = Catalog::discover(ws.path());
    config::Config cfg;

    // Keyword skill inference + validation brief generation
    AgentBlueprint bp = PromptBuilder::build_offline_blueprint(
        Agent::Coder,
        "Fix crash bug and write unit test coverage",
        std::string_view("t-010"),
        plan_parse::ValidationDirective::Validate,
        catalog,
        cfg);
    bp.reasoning = "Selected coder archetype with debugging and testing skills";
    ASSERT_EQ(bp.base_agent, Agent::Coder);
    ASSERT_FALSE(bp.no_validate);
    ASSERT_TRUE(bp.validation_brief.has_value());
    ASSERT_CONTAINS(*bp.validation_brief, "leave_verdict");

    std::string err;
    ASSERT_TRUE(PromptBuilder::save_blueprint(prompts_dir, "t-010", bp, &err));
    ASSERT_TRUE(std::filesystem::exists(prompts_dir / "t-010.md"));
    ASSERT_TRUE(std::filesystem::exists(prompts_dir / "t-010-validation.md"));
    ASSERT_FALSE(std::filesystem::exists(prompts_dir / "t-010-validation-skip.md"));

    // Round-trip preserves role_name, base_agent, allowed_tools, and reasoning!
    auto loaded = PromptBuilder::load_saved_blueprint(prompts_dir, "t-010");
    ASSERT_TRUE(loaded.has_value());
    ASSERT_EQ(loaded->role_name, bp.role_name);
    ASSERT_EQ(loaded->base_agent, Agent::Coder);
    ASSERT_TRUE(loaded->reasoning.has_value());
    ASSERT_EQ(*loaded->reasoning, "Selected coder archetype with debugging and testing skills");

    // Switching to NoValidate (or ad-hoc skip) deletes stale -validation.md and writes -validation-skip.md
    ASSERT_TRUE(PromptBuilder::record_adhoc_no_validation(
        prompts_dir, "t-010", "Ad-hoc skip for docs tweak", &err));
    ASSERT_FALSE(std::filesystem::exists(prompts_dir / "t-010-validation.md"));
    ASSERT_TRUE(std::filesystem::exists(prompts_dir / "t-010-validation-skip.md"));

    // pregenerate_for_plan_offline only generates blueprints for pending [ ] tasks
    const std::string plan_md =
        "# Execution Plan\n"
        "- [x] t-001: Already done (coder)\n"
        "- [ ] t-002: Audit architecture (no-validate) (researcher)\n"
        "- [ ] t-003: Build widget (validate) (coder)\n";
    PromptBuilder::pregenerate_for_plan_offline(plan_md, catalog, prompts_dir);
    ASSERT_FALSE(std::filesystem::exists(prompts_dir / "t-001.md"));
    ASSERT_TRUE(std::filesystem::exists(prompts_dir / "t-002.md"));
    ASSERT_TRUE(std::filesystem::exists(prompts_dir / "t-002-validation-skip.md"));
    ASSERT_FALSE(std::filesystem::exists(prompts_dir / "t-002-validation.md"));
    ASSERT_TRUE(std::filesystem::exists(prompts_dir / "t-003.md"));
    ASSERT_TRUE(std::filesystem::exists(prompts_dir / "t-003-validation.md"));
}

MARMEL_TEST(fix_loop_hard_cap_formula_thinking_nudge_replan_and_verdict_priority) {
    // 1. resolve_fix_loop_hard_cap_secs (/6 with 60s floor)
    ASSERT_EQ(runner::resolve_fix_loop_hard_cap_secs(0), 0ULL);
    ASSERT_EQ(runner::resolve_fix_loop_hard_cap_secs(120), 60ULL);
    ASSERT_EQ(runner::resolve_fix_loop_hard_cap_secs(3600), 600ULL);
    ASSERT_EQ(runner::resolve_fix_loop_hard_cap_secs(6000), 1000ULL);

    // 2. 5 consecutive empty/thinking-only turns force REPLAN REQUIRED
    TempDir ws("fixloop_nudge");
    ScopedWorkspaceRoot ws_guard(ws.path());

    MockHttpServer nudge_srv([](const HttpRequest&) -> HttpResponse {
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        r.stream_chunks = {make_sse_chat_response("", "still thinking endlessly...", "stop")};
        return r;
    });

    config::Config cfg;
    cfg.backend_url = nudge_srv.v1_url();
    cfg.model = "nudge-model";
    llm::ChatClient client(nudge_srv.v1_url(), "nudge-model");
    client.with_retry_base_ms(5);

    manager::ContextEngine ctx(16384);
    ctx.set_system_prompt("You are a coder.");
    ctx.set_goal("Solve task");
    auto tools = runner::assemble_tools(Agent::Coder, nullptr, cfg);
    auto caller = ToolCaller::for_specialist(Agent::Coder);
    auto mon = monitor::HarnessMonitor::with_new_stats();
    llm::VecSink sink;
    async::CancelToken token;

    auto nudge_res = runner::run_fix_loop(
        client, ctx, llm::StreamConfig::from_config(cfg), tools, caller,
        "coder-nudge", mon, sink, token, runner::FixLoopBounds{20, 60, 60}, false);
    ASSERT_FALSE(nudge_res.aborted);
    ASSERT_EQ(nudge_res.tools_executed_count, 0U);
    ASSERT_CONTAINS(nudge_res.final_text, std::string(markers::MARKER_REPLAN));

    // 3. Validator pre-dispatch leave_verdict priority: when bundled with read_file in one turn,
    // leave_verdict terminates the loop immediately without wasting tool executions!
    ASSERT_TRUE(fs::write_file_atomic(ws.path() / "a.txt", "hello"));
    std::atomic<int> val_reqs{0};
    MockHttpServer verdict_srv([&](const HttpRequest&) -> HttpResponse {
        ++val_reqs;
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        // Emit two tool calls in the same assistant turn: read_file + leave_verdict
        r.stream_chunks = {
            "data: {\"id\":\"v1\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":["
            "{\"index\":0,\"id\":\"tc_r\",\"type\":\"function\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\\\"a.txt\\\"}\"}},"
            "{\"index\":1,\"id\":\"tc_v\",\"type\":\"function\",\"function\":{\"name\":\"leave_verdict\",\"arguments\":\"{\\\"verdict\\\":\\\"APPROVED\\\",\\\"comments\\\":\\\"All verified\\\"}\"}}"
            "]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n"
        };
        return r;
    });

    llm::ChatClient vclient(verdict_srv.v1_url(), "val-model");
    vclient.with_retry_base_ms(5);
    manager::ContextEngine vctx(16384);
    vctx.set_system_prompt("You are validator.");
    vctx.set_goal("Validate a.txt");
    auto vtools = runner::assemble_tools(Agent::Validator, nullptr, cfg);
    auto vcaller = ToolCaller::for_specialist(Agent::Validator);
    llm::VecSink vsink;

    auto vres = runner::run_fix_loop(
        vclient, vctx, llm::StreamConfig::from_config(cfg), vtools, vcaller,
        "validator-priority", mon, vsink, token, runner::FixLoopBounds{10, 60, 60}, true);
    ASSERT_TRUE(vres.verdict_recorded);
    ASSERT_EQ(val_reqs.load(), 1);
    ASSERT_EQ(vres.tools_executed_count, 0U); // leave_verdict intercepted BEFORE read_file ran!
    ASSERT_TRUE(vres.verdict_payload.has_value());
    ASSERT_CONTAINS(*vres.verdict_payload, "\"approved\":true");
    ASSERT_CONTAINS(*vres.verdict_payload, "All verified");
}

MARMEL_TEST(validation_abort_returns_clean_outcome_and_multi_round_specialist_lifecycle) {
    TempDir ws("val_multi_round");
    ScopedWorkspaceRoot ws_guard(ws.path());
    orchestrator::clear_all_workers_for_test();

    // 1. Pre-cancelled token returns ValidationOutcomeKind::Aborted cleanly (no uncaught throw!)
    {
        MockHttpServer dummy_srv([](const HttpRequest&) -> HttpResponse {
            HttpResponse r;
            r.status = 200;
            r.content_type = "text/event-stream";
            r.stream_chunks = {make_sse_chat_response("unused")};
            return r;
        });
        config::Config cfg;
        cfg.backend_url = dummy_srv.v1_url();
        cfg.model = "val-abort";
        async::CancelToken cancelled_tok;
        cancelled_tok.cancel();

        IsolatedContext ictx;
        ictx.brief = "Check file";
        ictx.task_id = "t-abort";
        auto out = validation::run_automated_validation(
            Agent::Coder, ictx, "Done.\nMISSION COMPLETE [t-abort]", cfg, cancelled_tok, 1);
        ASSERT_EQ(out.kind, validation::ValidationOutcomeKind::Aborted);
    }

    // 2. Full run_specialist_live multi-round loop:
    //    Req 1 (coder): write_file(calc.txt, "v1")
    //    Req 2 (coder): claims MISSION COMPLETE [t-020]
    //    Req 3 (validator round 1): REJECTED ("must write v2")
    //    Req 4 (coder revision): write_file(calc.txt, "v2")
    //    Req 5 (coder revision): claims MISSION COMPLETE [t-020]
    //    Req 6 (validator round 2): APPROVED
    std::atomic<int> step{0};
    MockHttpServer srv([&](const HttpRequest&) -> HttpResponse {
        const int s = ++step;
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        switch (s) {
            case 1:
                r.stream_chunks = {make_sse_tool_call_response(
                    "c1", "write_file", R"({"path":"calc.txt","content":"v1\n"})")};
                break;
            case 2:
                r.stream_chunks = {make_sse_chat_response("Wrote v1.\nMISSION COMPLETE [t-020]")};
                break;
            case 3:
                r.stream_chunks = {make_sse_tool_call_response(
                    "v1", "leave_verdict",
                    R"({"verdict":"REJECTED","critique":"calc.txt must contain v2"})")};
                break;
            case 4:
                r.stream_chunks = {make_sse_tool_call_response(
                    "c2", "write_file", R"({"path":"calc.txt","content":"v2\n"})")};
                break;
            case 5:
                r.stream_chunks = {make_sse_chat_response("Updated to v2.\nMISSION COMPLETE [t-020]")};
                break;
            default:
                r.stream_chunks = {make_sse_tool_call_response(
                    "v2", "leave_verdict",
                    R"({"verdict":"APPROVED","comments":"Verified v2"})")};
                break;
        }
        return r;
    });

    config::Config cfg;
    cfg.backend_url = srv.v1_url();
    cfg.model = "multi-round-model";
    cfg.orchestration.specialists["coder"].enable_validator = true;
    cfg.orchestration.specialists["coder"].max_validator_iterations = 3;
    config::set_active(cfg);

    IsolatedContext ictx;
    ictx.role_system_prompt = agent_system_prompt(Agent::Coder);
    ictx.brief = "Create calc.txt with v2";
    ictx.task_id = "t-020";
    async::CancelToken tok;

    std::string deliverable = runner::run_specialist_live(Agent::Coder, ictx, tok);
    ASSERT_TRUE(markers::has_complete_marker(deliverable));
    ASSERT_EQ(step.load(), 6);

    std::ifstream ifs(ws.path() / "calc.txt");
    std::string contents((std::istreambuf_iterator<char>(ifs)), {});
    ASSERT_EQ(contents, "v2\n");

    config::clear_active();
    orchestrator::clear_all_workers_for_test();
}

MARMEL_TEST(marker_gated_checkoff_schema_charge_and_rebirth_system_role) {
    TempDir ws("checkoff_schema");
    const manager::Plan plan = manager::Plan::at(ws.path() / ".marmel");
    ASSERT_TRUE(plan.create("# Plan\n- [ ] t-001: First\n- [ ] t-002: Second\n"));

    // Missing marker -> SkippedNotComplete
    auto co1 = ui::session_runner::marker_gated_check_off(
        plan, std::nullopt, "Finished everything without marker.", std::string_view("t-001"));
    ASSERT_EQ(co1.kind, ui::session_runner::CheckOffOutcomeKind::SkippedNotComplete);
    ASSERT_TRUE(ui::session_runner::check_off_warning("t-001", co1).has_value());

    // Mismatched task_id in marker -> SkippedNotComplete
    auto co2 = ui::session_runner::marker_gated_check_off(
        plan, std::nullopt, "Done.\nMISSION COMPLETE [t-002]", std::string_view("t-001"));
    ASSERT_EQ(co2.kind, ui::session_runner::CheckOffOutcomeKind::SkippedNotComplete);

    // FAILED marker -> SkippedNotComplete
    auto co3 = ui::session_runner::marker_gated_check_off(
        plan, std::nullopt, "MISSION COMPLETE [t-001]\nFAILED: broken tests", std::string_view("t-001"));
    ASSERT_EQ(co3.kind, ui::session_runner::CheckOffOutcomeKind::SkippedNotComplete);

    // Valid matching marker -> CheckedOff + idempotent repeat
    auto co4 = ui::session_runner::marker_gated_check_off(
        plan, std::nullopt, "All green.\nMISSION COMPLETE [t-001]", std::string_view("t-001"));
    ASSERT_EQ(co4.kind, ui::session_runner::CheckOffOutcomeKind::CheckedOff);
    ASSERT_FALSE(ui::session_runner::check_off_warning("t-001", co4).has_value());
    auto co4_dup = ui::session_runner::marker_gated_check_off(
        plan, std::nullopt, "All green.\nMISSION COMPLETE [t-001]", std::string_view("t-001"));
    ASSERT_EQ(co4_dup.kind, ui::session_runner::CheckOffOutcomeKind::CheckedOff);

    // Specialist schema charge increases total token_count() deterministically
    config::Config cfg;
    manager::ContextEngine ctx(32768);
    ctx.set_system_prompt("You are Coder.");
    ctx.set_goal("Build feature");
    const std::size_t before_schema = ctx.request_token_count();
    auto tools = runner::assemble_tools(Agent::Coder, nullptr, cfg);
    ctx.set_tools(tools);
    ASSERT_TRUE(ctx.tool_schema_tokens() > 0U);
    ASSERT_TRUE(ctx.request_token_count() > before_schema);

    // Rebirth preserves pinned System role [0] and User goal [1] and compacts tail cleanly
    for (int i = 0; i < 8; ++i) {
        ctx.push(types::Message::assistant("Progress step " + std::to_string(i)));
        ctx.push(types::Message::user("Ack " + std::to_string(i)));
    }
    ctx.perform_rebirth("Checkpoint: t-001 done; next implement t-002.");
    ASSERT_EQ(ctx.messages()[0].role, types::MsgRole::System);
    ASSERT_EQ(ctx.messages()[0].content.value_or(""), "You are Coder.");
    ASSERT_EQ(ctx.messages()[1].role, types::MsgRole::User);
    ASSERT_EQ(ctx.messages()[1].content.value_or(""), "Build feature");
    ASSERT_EQ(ctx.consecutive_rebirths(), 1U);
}

MARMEL_TEST(prompt_builder_llm_live_synthesis_context_snippets_and_fallback) {
    struct LiveEnvGuard {
        std::optional<std::string> prev;
        LiveEnvGuard() {
            if (const char* p = std::getenv("MARMEL_LIVE_TEST")) prev = std::string(p);
            ::setenv("MARMEL_LIVE_TEST", "1", 1);
        }
        ~LiveEnvGuard() {
            if (prev.has_value()) ::setenv("MARMEL_LIVE_TEST", prev->c_str(), 1);
            else ::unsetenv("MARMEL_LIVE_TEST");
        }
    } env_guard;

    std::atomic<int> call_num{0};
    std::string captured_req_body;
    MockHttpServer srv([&](const HttpRequest& req) -> HttpResponse {
        const int n = ++call_num;
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        if (n == 1) {
            captured_req_body = req.body;
            const std::string json_reply =
                "```json\n"
                "{\n"
                "  \"role_name\": \"parser_coder\",\n"
                "  \"reasoning\": \"Selected strict read/write/run allowlist for parser task.\",\n"
                "  \"selected_skills\": [\"clean_code\", \"testing\"],\n"
                "  \"allowed_tools\": [\"read_file\", \"write_file\", \"run_command\"],\n"
                "  \"system_prompt\": \"You are a specialized parser coder.\"\n"
                "}\n"
                "```";
            r.stream_chunks = {make_sse_chat_response(json_reply, "", "stop")};
        } else {
            // Malformed non-JSON reply forces deterministic offline fallback
            r.stream_chunks = {make_sse_chat_response("Sorry, not valid JSON at all!", "", "stop")};
        }
        return r;
    });

    config::Config cfg;
    cfg.backend_url = srv.v1_url();
    cfg.model = "architect-model";
    Catalog catalog = Catalog::built_in_only();

    // 1. Valid LLM JSON blueprint preserves role_name, system_prompt, reasoning,
    //    selected_skills, allowed_tools (+ auto-added rebirth), and forwards context_snippets!
    auto bp = PromptBuilder::build_blueprint_llm(
        Agent::Coder,
        "Implement RFC parser",
        std::string_view("t-parser"),
        plan_parse::ValidationDirective::Validate,
        catalog,
        cfg,
        nullptr,
        {"Snippet A: parser lives in src/parser.cpp"});
    ASSERT_CONTAINS(captured_req_body, "Snippet A: parser lives in src/parser.cpp");
    ASSERT_EQ(bp.role_name, "parser_coder");
    ASSERT_CONTAINS(bp.system_prompt, "specialized parser coder");
    ASSERT_TRUE(bp.validation_brief.has_value());
    ASSERT_CONTAINS(*bp.validation_brief, "t-parser");
    ASSERT_TRUE(bp.reasoning.has_value());
    ASSERT_CONTAINS(*bp.reasoning, "strict read/write/run allowlist");
    ASSERT_EQ(bp.skills.size(), 2U);
    ASSERT_EQ(bp.allowed_tools.size(), 4U); // 3 requested + auto-appended "rebirth"

    // 2. Malformed LLM output gracefully falls back to valid offline blueprint
    auto fallback = PromptBuilder::build_blueprint_llm(
        Agent::Researcher,
        "Survey codebase modules",
        std::string_view("t-survey"),
        plan_parse::ValidationDirective::NoValidate,
        catalog,
        cfg);
    ASSERT_FALSE(fallback.system_prompt.empty());
    ASSERT_FALSE(fallback.validation_brief.has_value());
}

MARMEL_TEST_MAIN()

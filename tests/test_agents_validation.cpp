// SPDX-License-Identifier: AGPL-3.0-only
// Comprehensive unit & integration tests for agents: built-in roles, blueprint
// parsing, skill/archetype/nested AGENTS.md catalog discovery, validation brief
// probing, automated validation & plan auditing, deliverable marker revocation,
// and end-to-end specialist fix_loop execution over MockHttpServer.

#include "common/mock_http_server.hpp"
#include "common/test_harness.hpp"
#include "common/test_scratch.hpp"

#include <atomic>
#include <fstream>

#include "marmel/agents/catalog.hpp"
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
#include "marmel/markers.hpp"

using namespace marmel;
using namespace marmel::agents;
using namespace marmel::test;

MARMEL_TEST(roles_aliases_and_delegation_request_json) {
    ASSERT_EQ(agent_from_str("coder").value(), Agent::Coder);
    ASSERT_EQ(agent_from_str("researcher").value(), Agent::Researcher);
    ASSERT_EQ(agent_from_str("debugger").value(), Agent::Debugger);
    ASSERT_EQ(agent_from_str("validator").value(), Agent::Validator);
    ASSERT_EQ(agent_from_str("generalist").value(), Agent::Generalist);
    ASSERT_EQ(agent_from_str("planner").value(), Agent::Planner);
    ASSERT_FALSE(agent_from_str("nonexistent_role").has_value());

    for (Agent a : {Agent::Coder, Agent::Researcher, Agent::Debugger,
                    Agent::Validator, Agent::Generalist, Agent::Planner}) {
        ASSERT_FALSE(agent_system_prompt(a).empty());
        auto sp = make_specialist(a);
        ASSERT_TRUE(sp != nullptr);
        ASSERT_EQ(sp->name(), a);
    }

    DelegationRequest req;
    req.agent_name = Agent::Coder;
    req.prompt = "Implement module X";
    req.task_id = "t-007";
    req.snippets = {"src/x.cpp"};
    Json j = req.to_json();
    auto decoded = DelegationRequest::from_json(j);
    ASSERT_TRUE(decoded.has_value());
    ASSERT_EQ(decoded->agent_name, Agent::Coder);
    ASSERT_EQ(decoded->prompt, "Implement module X");
    ASSERT_EQ(decoded->task_id.value_or(""), "t-007");
}

MARMEL_TEST(catalog_skills_archetypes_and_nested_instructions) {
    TempDir ws("marmel_catalog");
    std::filesystem::create_directories(ws.path() / "skills");
    std::filesystem::create_directories(ws.path() / "sub/nested");

    ASSERT_TRUE(harness::fs::write_file_atomic(
        ws.path() / "skills/custom_cpp.md",
        "---\nname: Custom C++\ndescription: Strict C++20 rules\ntools: [read_file, write_file]\n---\nAlways use RAII.\n"));
    ASSERT_TRUE(harness::fs::write_file_atomic(
        ws.path() / "AGENTS.md",
        "Root agent instructions: keep code clean.\n"));
    ASSERT_TRUE(harness::fs::write_file_atomic(
        ws.path() / "sub/CLAUDE.md",
        "Subdir instructions: preserve ABI.\n"));
    ASSERT_TRUE(harness::fs::write_file_atomic(
        ws.path() / "sub/nested/GEMINI.md",
        "Nested instructions: zero allocations.\n"));

    auto cat = Catalog::discover(ws.path());
    ASSERT_TRUE(cat.find_skill("custom_cpp") != nullptr);
    ASSERT_EQ(cat.find_skill("custom_cpp")->name, "Custom C++");
    ASSERT_CONTAINS(cat.find_skill("custom_cpp")->body, "Always use RAII.");
    ASSERT_FALSE(cat.render_catalog_summary().empty());

    std::string root_inst = load_project_instructions(ws.path());
    ASSERT_CONTAINS(root_inst, "Root agent instructions");

    std::string nested = nested_instructions_for(ws.path(), ws.path() / "sub/nested");
    ASSERT_CONTAINS(nested, "Subdir instructions");
    ASSERT_CONTAINS(nested, "Nested instructions");
}

MARMEL_TEST(validation_brief_probe_and_leave_verdict_parsing) {
    TempDir prompts("marmel_val_briefs");
    auto absent = validation::probe_validation_brief(prompts.path(), "t-001");
    ASSERT_EQ(absent.kind, validation::ValidationBriefKind::Absent);

    auto invalid = validation::probe_validation_brief(prompts.path(), "../evil");
    ASSERT_EQ(invalid.kind, validation::ValidationBriefKind::InvalidTaskId);

    ASSERT_TRUE(harness::fs::write_file_atomic(prompts.path() / "t-002-validation.md", "   \n\t  "));
    auto blank = validation::probe_validation_brief(prompts.path(), "t-002");
    ASSERT_EQ(blank.kind, validation::ValidationBriefKind::Blank);

    ASSERT_TRUE(harness::fs::write_file_atomic(prompts.path() / "t-003-validation.md", "Check all edge cases."));
    auto present = validation::probe_validation_brief(prompts.path(), "t-003");
    ASSERT_EQ(present.kind, validation::ValidationBriefKind::Present);
    ASSERT_CONTAINS(present.text, "Check all edge cases.");

    ASSERT_TRUE(validation::is_leave_verdict_tool("leave_verdict"));
    ASSERT_TRUE(validation::is_leave_verdict_tool("terminal__leave_verdict"));
    ASSERT_FALSE(validation::is_leave_verdict_tool("read_file"));

    auto approved = validation::parse_leave_verdict_args(
        Json::object({{"verdict", "APPROVED"}, {"comments", "Looks solid"}}));
    ASSERT_TRUE(approved.has_value());
    ASSERT_TRUE(approved->is_approved());

    auto rejected = validation::parse_leave_verdict_args(
        Json::object({{"verdict", "REJECTED"}, {"critique", "Missing null check"}}));
    ASSERT_TRUE(rejected.has_value());
    ASSERT_FALSE(rejected->is_approved());
    ASSERT_EQ(rejected->critique().value_or(""), "Missing null check");
}

MARMEL_TEST(validation_plan_audit_and_automated_validation_over_mock_llm) {
    TempDir ws("marmel_val_mock");
    harness::ScopedWorkspaceRoot ws_guard(ws.path());

    std::atomic<int> call_num{0};
    MockHttpServer srv([&](const HttpRequest&) -> HttpResponse {
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        int n = ++call_num;
        if (n == 1) {
            r.stream_chunks = {make_sse_tool_call_response(
                "v1", "leave_verdict",
                R"({"verdict":"APPROVED","comments":"Plan covers every requirement"})")};
        } else {
            r.stream_chunks = {make_sse_tool_call_response(
                "v2", "leave_verdict",
                R"({"verdict":"REJECTED","critique":"Missing unit test for empty input"})")};
        }
        return r;
    });

    config::Config cfg;
    cfg.backend_url = srv.v1_url();
    cfg.model = "mock-val";
    async::CancelToken token;

    auto audit = validation::run_plan_validation(
        "# Execution Plan\n- [ ] t-001: Implement feature\n", cfg, token);
    ASSERT_EQ(audit.kind, validation::PlanAuditOutcomeKind::Approved);

    IsolatedContext ctx;
    ctx.brief = "Implement parser";
    ctx.task_id = "t-001";
    auto val = validation::run_automated_validation(
        Agent::Coder, ctx, "Implemented parser.\nMISSION COMPLETE [t-001]", cfg, token, 1);
    ASSERT_EQ(val.kind, validation::ValidationOutcomeKind::Rejected);
    ASSERT_CONTAINS(val.text, "Missing unit test");
}

MARMEL_TEST(runner_deliverable_assembly_and_end_to_end_fix_loop) {
    // 1. Deliverable assembly revokes MISSION COMPLETE when validation failed
    std::string ok_deliv = runner::assemble_final_deliverable(
        "Done cleanly.\nMISSION COMPLETE", "t-005", true);
    ASSERT_TRUE(markers::has_complete_marker(ok_deliv));

    std::string rev_deliv = runner::assemble_final_deliverable(
        "Done cleanly.\nMISSION COMPLETE [t-005]", "t-005", false, "tests failed");
    ASSERT_FALSE(markers::has_complete_marker(rev_deliv));
    ASSERT_TRUE(markers::has_revocation_marker(rev_deliv) || markers::has_failure_marker(rev_deliv));

    // 2. End-to-end fix_loop invoking write_file then completing
    TempDir ws("marmel_fixloop_ws");
    harness::ScopedWorkspaceRoot ws_guard(ws.path());

    std::atomic<int> turn{0};
    MockHttpServer srv([&](const HttpRequest&) -> HttpResponse {
        HttpResponse r;
        r.status = 200;
        r.content_type = "text/event-stream";
        if (++turn == 1) {
            r.stream_chunks = {make_sse_tool_call_response(
                "tc_write", "write_file",
                R"({"path":"hello.cpp","content":"int main() { return 0; }\n"})")};
        } else {
            r.stream_chunks = {make_sse_chat_response(
                "Created hello.cpp successfully.\nMISSION COMPLETE [t-010]")};
        }
        return r;
    });

    config::Config cfg;
    cfg.backend_url = srv.v1_url();
    cfg.model = "coder-model";
    llm::ChatClient client(srv.v1_url(), "coder-model");
    client.with_retry_base_ms(5);

    manager::ContextEngine ctx(16384);
    ctx.set_system_prompt("You are a coder.");
    ctx.set_goal("Create hello.cpp");

    llm::StreamConfig scfg = llm::StreamConfig::from_config(cfg);
    auto tools = runner::assemble_tools(Agent::Coder, nullptr, cfg);
    auto caller = harness::ToolCaller::for_specialist(Agent::Coder);
    auto mon = harness::monitor::HarnessMonitor::with_new_stats();
    llm::VecSink sink;
    async::CancelToken token;

    auto res = runner::run_fix_loop(
        client, ctx, scfg, tools, caller, "coder-t-010", mon, sink, token,
        runner::FixLoopBounds{10, 60}, false);

    ASSERT_FALSE(res.aborted);
    ASSERT_CONTAINS(res.final_text, "MISSION COMPLETE");
    ASSERT_TRUE(std::filesystem::exists(ws.path() / "hello.cpp"));
}

MARMEL_TEST_MAIN()

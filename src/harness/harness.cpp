// SPDX-License-Identifier: AGPL-3.0-only
// Unified tool harness dispatcher: scoped workspace root, MCP dispatch gate,
// built-in vs MCP resolution, role/blueprint allowlists, reply_to_arbitrator,
// leave_verdict identity gate, and output truncation cap.
// Rust origin: src/harness/mod.rs.

#include "marmel/harness/harness.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/agents/validation.hpp"
#include "marmel/config.hpp"
#include "marmel/debug_log.hpp"
#include "marmel/harness/fs.hpp"
#include "marmel/harness/plan.hpp"
#include "marmel/harness/pty.hpp"
#include "marmel/harness/search.hpp"
#include "marmel/llm/client.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/delegate.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/registry.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"
#include "marmel/ui/events.hpp"

namespace marmel::harness {

namespace {

std::shared_mutex g_workspace_mu;
std::optional<std::filesystem::path> g_workspace_root;
thread_local std::optional<std::filesystem::path> tl_workspace_root;

std::shared_mutex g_mcp_gate_mu;
std::shared_ptr<McpDispatchGate> g_mcp_gate;
thread_local std::shared_ptr<McpDispatchGate> tl_mcp_gate;

std::string mcp_still_starting_error(std::string_view name) {
    std::string_view server = name;
    if (auto sp = mcp::split_composed_name(name); sp.has_value()) {
        server = sp->first;
    }
    return "MCP server '" + std::string(server) + "' is still starting after " +
           std::to_string(MCP_READY_TIMEOUT.count()) + "s";
}

bool composed_name_is_policy_valid(std::string_view name) {
    auto sp = mcp::split_composed_name(name);
    if (!sp.has_value()) return false;
    auto verdict = mcp_registration_verdict(sp->first, sp->second, nullptr);
    return verdict.has_value() && *verdict == name;
}

bool wait_mcp_ready(const std::shared_ptr<mcp::McpManager>& mgr,
                    std::string_view name,
                    std::string& err_out) {
    if (!mgr) {
        err_out = "MCP manager unavailable";
        return false;
    }
    if (mgr->has_tool(name)) {
        return true;
    }
    auto st = mgr->boot_status();
    if (st.complete) {
        if (st.servers_total > 0 && st.servers_ready == 0 && !st.errors.empty()) {
            err_out = "MCP boot failed: " + st.errors.front();
            return false;
        }
        return true;
    }

    const auto deadline = std::chrono::steady_clock::now() + MCP_READY_TIMEOUT;
    while (std::chrono::steady_clock::now() < deadline) {
        if (mgr->has_tool(name)) {
            return true;
        }
        st = mgr->boot_status();
        if (st.complete) {
            if (st.servers_total > 0 && st.servers_ready == 0 && !st.errors.empty()) {
                err_out = "MCP boot failed: " + st.errors.front();
                return false;
            }
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    err_out = mcp_still_starting_error(name);
    return false;
}

bool may_author_plan(const ToolCaller& caller) {
    if (!caller.agent().has_value() || *caller.agent() != agents::Agent::Planner) {
        return false;
    }
    auto reg = orchestrator::SpecialistRegistry::canonical();
    auto ent = reg.resolve(agents::Agent::Planner);
    return ent && ent->allows(tool_names::TOOL_CREATE_PLAN);
}

bool may_record_verdict(const ToolCaller& caller) {
    if (!caller.agent().has_value() || *caller.agent() != agents::Agent::Validator) {
        return false;
    }
    auto reg = orchestrator::SpecialistRegistry::canonical();
    auto ent = reg.resolve(agents::Agent::Validator);
    return ent && ent->allows(tool_names::TOOL_LEAVE_VERDICT);
}

std::string resolve_reply_worker_identity(std::string_view caller) {
    if (auto tok = orchestrator::current_worker_token(); tok.has_value()) {
        auto keys = orchestrator::active_worker_keys_for_token(*tok);
        if (keys.size() == 1) {
            return keys.front();
        }
    }
    const auto active = orchestrator::list_active_workers();
    std::vector<std::string> matches;
    for (const auto& entry : active) {
        auto id = orchestrator::notice::worker_routing_identity(entry.key);
        if (id.routes(caller)) {
            matches.push_back(entry.key);
        }
    }
    if (matches.size() == 1) {
        return matches.front();
    }
    return std::string(text_util::trim(caller));
}

DispatchOutcome handle_reply_to_arbitrator(std::string_view caller, const Json& args) {
    std::string requested_notice_id;
    if (const Json* nid = args.get("notice_id"); nid && nid->is_string()) {
        requested_notice_id = nid->as_string();
    }
    const Json* msg_j = args.get("message");
    if (!msg_j || !msg_j->is_string()) {
        return {std::nullopt,
                ToolError::bad_arguments(std::string(tool_names::TOOL_REPLY_TO_ARBITRATOR),
                                         "missing mandatory string field `message`")};
    }
    const std::string& message = msg_j->as_string();

    const std::string worker_key = resolve_reply_worker_identity(caller);
    // Capture pending notice metadata BEFORE recording (recording resolves/moves it).
    auto pending_notice = orchestrator::notice::get_pending_notice(requested_notice_id);
    auto rec = orchestrator::notice::record_worker_reply_for_notice(requested_notice_id,
                                                                    worker_key, message);
    if (!rec.is_ok()) {
        const auto& rej = *rec.rejection;
        return {std::nullopt,
                ToolError::bad_arguments(
                    std::string(tool_names::TOOL_REPLY_TO_ARBITRATOR),
                    "reply rejected (" + rej.code + "): " + rej.message +
                        " — nothing was recorded and no notice was resolved; send the exact "
                        "`notice_id` shown as `ID: <notice_id>` in the delivered notice")};
    }

    const auto& reply_rec = *rec.reply;
    const std::string& notice_id = reply_rec.notice_id;
    orchestrator::notice::SteerNotice notice;
    if (pending_notice.has_value()) {
        notice = *pending_notice;
    } else {
        notice.notice_id = notice_id;
        notice.target_worker = worker_key;
    }

    orchestrator::emit_status("[" + std::string(caller) + "] Replied to notice " + notice_id +
                              " — Steer Arbitrator evaluating...");

    config::Config cfg;
    if (auto active = config::get_active(); active.has_value()) {
        cfg = *active;
    } else {
        try {
            cfg = config::load(std::nullopt);
        } catch (...) {
        }
    }

    llm::ChatClient client = llm::ChatClient::from_config(cfg);
    auto stats = std::make_shared<HarnessStats>();

    try {
        auto eval = orchestrator::notice::evaluate_worker_reply(client, notice, reply_rec, stats);
        if (text_util::eq_ignore_ascii_case(eval.decision, "AskFollowUp") &&
            eval.follow_up_prompt.has_value()) {
            const std::string& follow_up = *eval.follow_up_prompt;
            const std::string follow_up_target =
                text_util::trim(notice.target_worker).empty() ? std::string(caller)
                                                              : notice.target_worker;
            orchestrator::notice::SteerNotice fu;
            fu.notice_id = orchestrator::notice::next_notice_id();
            fu.target_worker = follow_up_target;
            fu.user_inquiry = follow_up;
            fu.created_at_ms = orchestrator::notice::notice_now_ms();
            orchestrator::notice::post_notice_to_worker(fu);

            if (eval.user_status.has_value()) {
                orchestrator::emit_event(ui::Event::steer_response(
                    "\n[Arbitrator]: " + *eval.user_status + "\n\n"));
            } else {
                orchestrator::emit_status("[Arbitrator]: Follow-up question sent to " +
                                          follow_up_target + " (" + fu.notice_id + ")");
            }

            std::string fu_record = "Forwarded follow-up " + fu.notice_id + " to " +
                                    follow_up_target + ": \"" + follow_up +
                                    "\" (awaiting specialist reply)\n[Specialist " +
                                    std::string(caller) + " prior reply]: " + message;
            orchestrator::record_steering_exchange(notice_id, notice.user_inquiry, fu_record);
            return {ToolResult::ok("Reply to notice '" + notice_id +
                                   "' received by Arbitrator. Arbitrator has posted follow-up "
                                   "question: \"" +
                                   follow_up + "\". Check notices and reply when ready."),
                    std::nullopt};
        }

        std::string resp = eval.response.value_or("Specialist [" + std::string(caller) +
                                                  "] explains: " + message);
        orchestrator::emit_event(ui::Event::steer_response("\n[Arbitrator]: " + resp + "\n\n"));
        std::string full_hist =
            (resp.find(message) != std::string::npos)
                ? resp
                : (resp + "\n[Specialist " + std::string(caller) + "]: " + message);
        orchestrator::record_steering_exchange(notice_id, notice.user_inquiry, full_hist);
        return {ToolResult::ok("Reply to Arbitrator for notice '" + notice_id +
                               "' recorded successfully (original inquiry: \"" +
                               notice.user_inquiry + "\")."),
                std::nullopt};
    } catch (const std::exception& ex) {
        std::string fallback = "Specialist [" + std::string(caller) + "] explains: " + message;
        orchestrator::emit_event(ui::Event::steer_response("\n[Arbitrator]: " + fallback + "\n\n"));
        orchestrator::record_steering_exchange(notice_id, notice.user_inquiry, fallback);
        return {ToolResult::ok("Reply to Arbitrator for notice '" + notice_id +
                               "' recorded successfully (original inquiry: \"" +
                               notice.user_inquiry + "\", note: " + ex.what() + ")."),
                std::nullopt};
    }
}

DispatchOutcome apply_truncation(DispatchOutcome outcome) {
    if (outcome.is_ok()) {
        outcome.ok->content = truncate_tool_output(std::move(outcome.ok->content), 10000);
    }
    return outcome;
}

std::optional<DispatchOutcome> try_dispatch_mcp(const ToolInvocation& inv) {
    auto gate = current_mcp_gate();
    if (!gate || !gate->allows_tool(inv.name)) {
        return std::nullopt;
    }
    std::string err;
    auto res = gate->call_tool(inv.name, inv.arguments, &err);
    if (res.has_value()) {
        return DispatchOutcome{ToolResult::ok(std::move(*res)), std::nullopt};
    }
    return DispatchOutcome{ToolResult::err(err.empty() ? "MCP tool error" : err), std::nullopt};
}

} // namespace

// ── McpDispatchGate ──────────────────────────────────────────────────────────

std::shared_ptr<McpDispatchGate> McpDispatchGate::build(std::shared_ptr<mcp::McpManager> manager) {
    auto gate = std::make_shared<McpDispatchGate>();
    gate->manager_ = std::move(manager);
    if (gate->manager_) {
        for (const auto& tool : gate->manager_->all_tools()) {
            mcp::McpNameError name_err;
            auto verdict = mcp_registration_verdict(tool.server_name, tool.name, &name_err);
            if (verdict.has_value()) {
                gate->allowed_.insert(*verdict);
            } else {
                gate->rejected_.push_back(McpToolRejection{tool.qualified_name(), name_err.message()});
            }
        }
    }
    return gate;
}

bool McpDispatchGate::allows_tool(std::string_view qualified_name) const {
    if (!manager_) return false;
    if (resolves_to_builtin_handler(qualified_name)) {
        if (manager_->has_tool(qualified_name)) {
            async::log_warn("harness::mcp",
                            "MCP tool '" + std::string(qualified_name) +
                                "' is ignored at dispatch: owned by built-in dispatcher");
        }
        return false;
    }
    if (allowed_.count(std::string(qualified_name)) > 0) {
        return true;
    }
    if (composed_name_is_policy_valid(qualified_name) && manager_->has_tool(qualified_name)) {
        return true;
    }
    auto st = manager_->boot_status();
    if (!st.complete && composed_name_is_policy_valid(qualified_name)) {
        return true;
    }
    return false;
}

std::optional<std::string> McpDispatchGate::call_tool(std::string_view qualified_name,
                                                      const Json& arguments,
                                                      std::string* err_out) const {
    if (!allows_tool(qualified_name)) {
        if (err_out) *err_out = "MCP tool '" + std::string(qualified_name) + "' not allowed";
        return std::nullopt;
    }
    std::string ready_err;
    if (!wait_mcp_ready(manager_, qualified_name, ready_err)) {
        if (err_out) *err_out = ready_err;
        return std::nullopt;
    }
    std::string call_err;
    auto out = manager_->call_tool(qualified_name, arguments, &call_err);
    if (!out.has_value()) {
        if (err_out) *err_out = "MCP tool error: " + call_err;
        return std::nullopt;
    }
    return out;
}

std::vector<mcp::McpTool> McpDispatchGate::allowed_tools_for(
    const std::vector<std::string>& servers) const {
    if (!manager_) return {};
    std::vector<mcp::McpTool> out;
    for (auto& tool : manager_->tools_for_servers(servers)) {
        std::string qname = tool.qualified_name();
        if (allowed_.count(qname) > 0 ||
            (composed_name_is_policy_valid(qname) && manager_->has_tool(qname))) {
            out.push_back(std::move(tool));
        }
    }
    return out;
}

std::optional<std::string> McpDispatchGate::server_instructions(std::string_view server_name) const {
    if (!manager_) return std::nullopt;
    if (mcp::validate_server_name(server_name).has_value()) return std::nullopt;
    return manager_->server_instructions(server_name);
}

// ── Workspace root & MCP gate scoping ────────────────────────────────────────

void set_workspace_root(const std::filesystem::path& root) {
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::canonical(root, ec);
    if (ec) abs = root;
    std::unique_lock<std::shared_mutex> lock(g_workspace_mu);
    g_workspace_root = std::move(abs);
}

std::filesystem::path get_workspace_root() {
    if (tl_workspace_root.has_value()) {
        return *tl_workspace_root;
    }
    {
        std::shared_lock<std::shared_mutex> lock(g_workspace_mu);
        if (g_workspace_root.has_value()) {
            std::error_code ec;
            if (std::filesystem::exists(*g_workspace_root, ec)) {
                return *g_workspace_root;
            }
        }
    }
    std::error_code ec;
    std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (ec) cwd = ".";
    std::filesystem::path canonical = std::filesystem::canonical(cwd, ec);
    if (ec) canonical = cwd;
    if (std::filesystem::exists(canonical, ec)) {
        set_workspace_root(canonical);
    }
    return canonical;
}

ScopedWorkspaceRoot::ScopedWorkspaceRoot(const std::filesystem::path& root)
    : prev_(tl_workspace_root) {
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::canonical(root, ec);
    tl_workspace_root = ec ? root : std::move(abs);
}

ScopedWorkspaceRoot::~ScopedWorkspaceRoot() {
    tl_workspace_root = std::move(prev_);
}

std::vector<McpToolRejection> set_mcp_manager(std::shared_ptr<mcp::McpManager> manager) {
    auto gate = McpDispatchGate::build(std::move(manager));
    for (const auto& rej : gate->rejected()) {
        async::log_warn("harness::mcp",
                        "Refusing MCP tool '" + rej.qualified_name + "': " + rej.reason);
    }
    auto rejected = gate->rejected();
    std::unique_lock<std::shared_mutex> lock(g_mcp_gate_mu);
    g_mcp_gate = std::move(gate);
    return rejected;
}

void clear_mcp_manager() {
    std::unique_lock<std::shared_mutex> lock(g_mcp_gate_mu);
    g_mcp_gate.reset();
}

std::shared_ptr<McpDispatchGate> current_mcp_gate() {
    if (tl_mcp_gate) return tl_mcp_gate;
    std::shared_lock<std::shared_mutex> lock(g_mcp_gate_mu);
    return g_mcp_gate;
}

ScopedMcpGate::ScopedMcpGate(std::shared_ptr<McpDispatchGate> gate)
    : prev_(std::move(tl_mcp_gate)) {
    tl_mcp_gate = std::move(gate);
}

ScopedMcpGate::~ScopedMcpGate() {
    tl_mcp_gate = std::move(prev_);
}

std::vector<mcp::McpTool> allowed_mcp_tools(const std::vector<std::string>& servers) {
    auto gate = current_mcp_gate();
    if (!gate) return {};
    return gate->allowed_tools_for(servers);
}

std::optional<std::string> mcp_server_instructions(std::string_view server_name) {
    auto gate = current_mcp_gate();
    if (!gate) return std::nullopt;
    return gate->server_instructions(server_name);
}

// ── Built-in vs MCP resolution & allowlist policy ────────────────────────────

std::string normalize_tool_name(std::string_view name) {
    if (auto norm = tool_names::normalize_tool_alias(name); norm.has_value()) {
        return std::string(*norm);
    }
    return std::string(name);
}

bool is_builtin_tool_name(std::string_view name) {
    for (std::string_view b : tool_names::CANONICAL_TOOL_NAMES) {
        if (b == name) return true;
    }
    return false;
}

bool resolves_to_builtin_handler(std::string_view name) {
    return is_builtin_tool_name(name) || is_builtin_tool_name(normalize_tool_name(name));
}

std::optional<std::string> mcp_registration_verdict(std::string_view server_name,
                                                    std::string_view raw_tool_name,
                                                    mcp::McpNameError* err_out) {
    if (auto err = mcp::validate_composed_registration(server_name, raw_tool_name);
        err.has_value()) {
        if (err_out) *err_out = *err;
        return std::nullopt;
    }
    std::string qualified = mcp::composed_name(server_name, raw_tool_name);
    if (resolves_to_builtin_handler(qualified)) {
        if (err_out) {
            err_out->kind = mcp::McpNameErrorKind::BuiltInCollision;
            err_out->qualified = qualified;
            err_out->builtin = normalize_tool_name(qualified);
        }
        return std::nullopt;
    }
    return qualified;
}

bool is_tool_allowed_for_caller(std::string_view tool_name, const ToolCaller& caller) {
    if (caller.kind == ToolCallerKind::Manager) {
        if (tool_name == tool_names::TOOL_DELEGATE_TASK ||
            tool_name == tool_names::TOOL_CREATE_PLAN ||
            tool_name == tool_names::TOOL_ARCHIVE_PLAN ||
            tool_name == tool_names::TOOL_PAUSE_EXECUTION ||
            tool_name == tool_names::TOOL_PAUSE_SUBAGENT ||
            tool_name == tool_names::TOOL_RESUME_SUBAGENT ||
            tool_name == tool_names::TOOL_REBIRTH ||
            tool_name == tool_names::TOOL_READ_FILE ||
            tool_name == tool_names::TOOL_GREP_SEARCH ||
            tool_name == tool_names::TOOL_GLOB ||
            tool_name == tool_names::TOOL_REPLY_TO_ARBITRATOR ||
            tool_names::is_sleep_tool_name(tool_name)) {
            return true;
        }
        auto gate = current_mcp_gate();
        return gate && gate->allows_tool(tool_name);
    }

    if (tool_name == tool_names::TOOL_PAUSE_SUBAGENT ||
        tool_name == tool_names::TOOL_RESUME_SUBAGENT) {
        return false;
    }
    if (tool_name == tool_names::TOOL_CREATE_PLAN && !may_author_plan(caller)) {
        return false;
    }
    if (agents::validation::is_leave_verdict_tool(tool_name) && !may_record_verdict(caller)) {
        return false;
    }
    if (auto gate = current_mcp_gate(); gate && gate->allows_tool(tool_name)) {
        return true;
    }

    const std::string gate_name = normalize_tool_name(tool_name);
    if (gate_name == tool_names::TOOL_REPLY_TO_ARBITRATOR) {
        return true;
    }

    if (caller.kind == ToolCallerKind::SpecialistWithTools) {
        for (const auto& t : caller.explicit_allowed_tools) {
            std::string norm = normalize_tool_name(t);
            if (norm == gate_name || t == tool_name || t == gate_name || norm == tool_name) {
                return true;
            }
        }
        return false;
    }

    if (caller.kind == ToolCallerKind::Specialist && caller.specialist.has_value()) {
        auto reg = orchestrator::SpecialistRegistry::canonical();
        auto ent = reg.resolve(*caller.specialist);
        return ent && (ent->allows(gate_name) || ent->allows(tool_name));
    }
    return false;
}

// ── Dispatchers ──────────────────────────────────────────────────────────────

DispatchOutcome dispatch(const ToolInvocation& inv, const async::CancelToken* cancel) {
    const std::string_view canon = tool_names::canonical_tool_spelling(inv.name);

    DispatchOutcome res;
    if (canon == tool_names::TOOL_DELEGATE_TASK) {
        res = orchestrator::handle_delegate_task_tool(inv.arguments, cancel);
    } else if (canon == tool_names::TOOL_READ_FILE || canon == tool_names::TERMINAL_READ_FILE) {
        res = fs::read_file(inv.arguments);
    } else if (canon == tool_names::TOOL_REPLACE || canon == tool_names::TERMINAL_REPLACE) {
        res = fs::replace(inv.arguments);
    } else if (canon == tool_names::TOOL_WRITE_FILE || canon == tool_names::TERMINAL_WRITE_FILE) {
        res = fs::write_file(inv.arguments);
    } else if (canon == tool_names::TOOL_RUN_COMMAND ||
               canon == tool_names::TERMINAL_RUN_COMMAND) {
        res = pty::run_command(inv.arguments, cancel);
    } else if (canon == tool_names::TOOL_GREP_SEARCH ||
               canon == tool_names::TERMINAL_GREP_SEARCH) {
        res = search::grep_search(inv.arguments);
    } else if (canon == tool_names::TOOL_GLOB || canon == tool_names::TERMINAL_GLOB) {
        res = search::glob(inv.arguments);
    } else if (canon == tool_names::TOOL_PTY_SPAWN) {
        res = pty::pty_spawn(inv.arguments);
    } else if (canon == tool_names::TOOL_PTY_WRITE) {
        res = pty::pty_write(inv.arguments);
    } else if (canon == tool_names::TOOL_PTY_READ) {
        res = pty::pty_read(inv.arguments);
    } else if (canon == tool_names::TOOL_PTY_CLOSE) {
        res = pty::pty_close(inv.arguments);
    } else if (canon == tool_names::TOOL_PTY_LIST) {
        res = pty::pty_list(inv.arguments);
    } else if (canon == tool_names::TOOL_CREATE_PLAN) {
        const Json* md = inv.arguments.get("plan_markdown");
        if (!md || !md->is_string()) md = inv.arguments.get("plan");
        if (md && md->is_string()) {
            res = plan::write_plan(md->as_string());
        } else {
            res = {ToolResult::err(
                       "create_plan requires a `plan_markdown` or `plan` string argument"),
                   std::nullopt};
        }
    } else if (canon == tool_names::TOOL_ARCHIVE_PLAN) {
        res = plan::archive_plan();
    } else if (canon == tool_names::TOOL_PAUSE_EXECUTION) {
        res = plan::handle_pause_execution(inv.arguments);
    } else if (canon == tool_names::TOOL_PAUSE_SUBAGENT) {
        res = plan::control_subagent(inv.arguments, true);
    } else if (canon == tool_names::TOOL_RESUME_SUBAGENT) {
        res = plan::control_subagent(inv.arguments, false);
    } else if (canon == tool_names::TOOL_SLEEP || canon == tool_names::TERMINAL_SLEEP) {
        res = sleep_tool::handle_sleep(inv.arguments, cancel);
    } else if (canon == tool_names::TOOL_REBIRTH) {
        res = {std::nullopt,
               ToolError::bad_arguments(std::string(tool_names::TOOL_REBIRTH),
                                        "rebirth requires a live ContextEngine")};
    } else if (auto mcp_res = try_dispatch_mcp(inv); mcp_res.has_value()) {
        return *mcp_res;
    } else {
        res = {std::nullopt, ToolError::unknown_tool(inv.name)};
    }
    return apply_truncation(std::move(res));
}

DispatchOutcome dispatch_manager(const ToolInvocation& inv, const async::CancelToken* cancel) {
    debug_log::log_tool_invocation("Manager", inv.name, inv.arguments);
    const auto started = std::chrono::steady_clock::now();
    const std::string_view name = inv.name;

    DispatchOutcome res;
    if (name == tool_names::TOOL_DELEGATE_TASK) {
        res = orchestrator::handle_delegate_task_tool(inv.arguments, cancel);
    } else if (name == tool_names::TOOL_CREATE_PLAN) {
        const Json* md = inv.arguments.get("plan");
        if (!md || !md->is_string()) md = inv.arguments.get("plan_markdown");
        if (md && md->is_string()) {
            res = plan::write_plan(md->as_string());
        } else {
            res = {ToolResult::err(
                       "create_plan requires a `plan` or `plan_markdown` string argument"),
                   std::nullopt};
        }
    } else if (name == tool_names::TOOL_ARCHIVE_PLAN) {
        res = plan::archive_plan();
    } else if (name == tool_names::TOOL_PAUSE_EXECUTION) {
        res = plan::handle_pause_execution(inv.arguments);
    } else if (name == tool_names::TOOL_PAUSE_SUBAGENT) {
        res = plan::control_subagent(inv.arguments, true);
    } else if (name == tool_names::TOOL_RESUME_SUBAGENT) {
        res = plan::control_subagent(inv.arguments, false);
    } else if (name == tool_names::TOOL_REBIRTH) {
        res = {std::nullopt,
               ToolError::bad_arguments(std::string(tool_names::TOOL_REBIRTH),
                                        "rebirth requires a live ContextEngine")};
    } else if (name == tool_names::TOOL_READ_FILE) {
        res = fs::read_file(inv.arguments);
    } else if (name == tool_names::TOOL_GREP_SEARCH) {
        res = search::grep_search(inv.arguments);
    } else if (name == tool_names::TOOL_GLOB) {
        res = search::glob(inv.arguments);
    } else if (tool_names::is_sleep_tool_name(name)) {
        res = sleep_tool::handle_sleep(inv.arguments, cancel);
    } else if (name == tool_names::TOOL_REPLY_TO_ARBITRATOR) {
        res = handle_reply_to_arbitrator("Manager", inv.arguments);
    } else if (auto mcp_res = try_dispatch_mcp(inv); mcp_res.has_value()) {
        res = std::move(*mcp_res);
    } else {
        res = {std::nullopt, ToolError::forbidden(inv.name, "Manager")};
    }

    const auto elapsed_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started)
            .count());
    if (res.is_ok()) {
        debug_log::log_tool_result("Manager", inv.name, elapsed_ms, res.ok->content,
                                   res.ok->is_error);
    } else {
        debug_log::log_tool_result("Manager", inv.name, elapsed_ms, res.err->message(), true);
    }
    return apply_truncation(std::move(res));
}

DispatchOutcome dispatch_specialist(const ToolInvocation& inv,
                                    const ToolCaller& caller,
                                    const async::CancelToken* cancel) {
    const std::string caller_label = caller.describe();
    const std::string caller_role = caller.role_name();
    debug_log::log_tool_invocation(caller_label, inv.name, inv.arguments);
    const auto started = std::chrono::steady_clock::now();

    auto log_and_return = [&](DispatchOutcome outcome) -> DispatchOutcome {
        const auto elapsed_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started)
                .count());
        if (outcome.is_ok()) {
            debug_log::log_tool_result(caller_label, inv.name, elapsed_ms, outcome.ok->content,
                                       outcome.ok->is_error);
        } else {
            debug_log::log_tool_result(caller_label, inv.name, elapsed_ms, outcome.err->message(),
                                       true);
        }
        return apply_truncation(std::move(outcome));
    };

    const std::string_view name = inv.name;
    if (name == tool_names::TOOL_PAUSE_SUBAGENT || name == tool_names::TOOL_RESUME_SUBAGENT ||
        (name == tool_names::TOOL_CREATE_PLAN && !may_author_plan(caller))) {
        return log_and_return({std::nullopt, ToolError::forbidden(inv.name, caller_role)});
    }

    if (!orchestrator::worker_pause::wait_for_current_worker()) {
        return log_and_return(
            {std::nullopt, ToolError::execution("Worker cancelled while paused")});
    }

    if (auto mcp_res = try_dispatch_mcp(inv); mcp_res.has_value()) {
        return log_and_return(std::move(*mcp_res));
    }

    if (!is_tool_allowed_for_caller(name, caller)) {
        return log_and_return({std::nullopt, ToolError::forbidden(inv.name, caller_role)});
    }

    const std::string_view canon = tool_names::canonical_tool_spelling(name);
    DispatchOutcome res;
    if (canon == tool_names::TOOL_CREATE_PLAN) {
        const Json* md = inv.arguments.get("plan_markdown");
        if (!md || !md->is_string()) md = inv.arguments.get("plan");
        if (md && md->is_string()) {
            res = plan::write_plan(md->as_string());
        } else {
            res = {ToolResult::err(
                       "create_plan requires a `plan_markdown` or `plan` string argument"),
                   std::nullopt};
        }
    } else if (canon == tool_names::TOOL_ARCHIVE_PLAN) {
        res = plan::archive_plan();
    } else if (canon == tool_names::TOOL_PAUSE_EXECUTION) {
        res = plan::handle_pause_execution(inv.arguments);
    } else if (canon == tool_names::TOOL_PAUSE_SUBAGENT) {
        res = plan::control_subagent(inv.arguments, true);
    } else if (canon == tool_names::TOOL_RESUME_SUBAGENT) {
        res = plan::control_subagent(inv.arguments, false);
    } else if (canon == tool_names::TOOL_READ_FILE || canon == tool_names::TERMINAL_READ_FILE) {
        res = fs::read_file(inv.arguments);
    } else if (canon == tool_names::TOOL_WRITE_FILE || canon == tool_names::TERMINAL_WRITE_FILE) {
        res = fs::write_file(inv.arguments);
    } else if (canon == tool_names::TOOL_REPLACE || canon == tool_names::TERMINAL_REPLACE) {
        res = fs::replace(inv.arguments);
    } else if (canon == tool_names::TOOL_RUN_COMMAND ||
               canon == tool_names::TERMINAL_RUN_COMMAND) {
        res = pty::run_command(inv.arguments, cancel);
    } else if (canon == tool_names::TOOL_GREP_SEARCH ||
               canon == tool_names::TERMINAL_GREP_SEARCH) {
        res = search::grep_search(inv.arguments);
    } else if (canon == tool_names::TOOL_GLOB || canon == tool_names::TERMINAL_GLOB) {
        res = search::glob(inv.arguments);
    } else if (canon == tool_names::TOOL_PTY_SPAWN) {
        res = pty::pty_spawn(inv.arguments);
    } else if (canon == tool_names::TOOL_PTY_WRITE) {
        res = pty::pty_write(inv.arguments);
    } else if (canon == tool_names::TOOL_PTY_READ) {
        res = pty::pty_read(inv.arguments);
    } else if (canon == tool_names::TOOL_PTY_CLOSE) {
        res = pty::pty_close(inv.arguments);
    } else if (canon == tool_names::TOOL_PTY_LIST) {
        res = pty::pty_list(inv.arguments);
    } else if (canon == tool_names::TOOL_DELEGATE_TASK) {
        res = orchestrator::handle_delegate_task_tool(inv.arguments, cancel);
    } else if (agents::validation::is_leave_verdict_tool(name)) {
        if (!may_record_verdict(caller)) {
            async::log_warn("harness",
                            "Refusing leave_verdict for non-validator caller " + caller_role);
            res = {std::nullopt, ToolError::forbidden(inv.name, caller_role)};
        } else {
            auto parsed = agents::validation::parse_leave_verdict_args(inv.arguments);
            if (!parsed.has_value()) {
                res = {std::nullopt,
                       ToolError::bad_arguments(
                           std::string(tool_names::TOOL_LEAVE_VERDICT),
                           "missing mandatory string field `verdict` ('APPROVED' or 'REJECTED')")};
            } else {
                const std::string verdict_str = parsed->is_approved() ? "APPROVED" : "REJECTED";
                res = {ToolResult::ok("Verdict recorded via leave_verdict: " + verdict_str +
                                      " with comments: " + parsed->text),
                       std::nullopt};
            }
        }
    } else if (canon == tool_names::TOOL_SLEEP || canon == tool_names::TERMINAL_SLEEP) {
        res = sleep_tool::handle_sleep(inv.arguments, cancel);
    } else if (canon == tool_names::TOOL_REPLY_TO_ARBITRATOR) {
        res = handle_reply_to_arbitrator(caller_role, inv.arguments);
    } else if (canon == tool_names::TOOL_REBIRTH) {
        res = {std::nullopt,
               ToolError::bad_arguments(std::string(tool_names::TOOL_REBIRTH),
                                        "rebirth requires a live ContextEngine")};
    } else {
        res = {std::nullopt, ToolError::unknown_tool(inv.name)};
    }
    return log_and_return(std::move(res));
}

// ── Output length limit preserving structured truncation footers ─────────────

std::string truncate_tool_output(std::string output, std::size_t max_chars) {
    std::string upper = text_util::to_ascii_upper(output);
    if (upper.find("# EXECUTION PLAN") != std::string::npos ||
        upper.find("IMPLEMENTATION PLAN") != std::string::npos) {
        return output;
    }

    if (output.size() <= max_chars) {
        return output;
    }

    const std::size_t full_len = output.size();
    const std::size_t head_target = std::min<std::size_t>(7000, max_chars * 7 / 10);
    const std::size_t tail_target = std::min<std::size_t>(2000, max_chars / 5);

    std::size_t head_end = text_util::floor_char_boundary(output, head_target);
    std::size_t tail_start = (full_len > tail_target) ? (full_len - tail_target) : 0;
    while (tail_start < full_len && !text_util::is_char_boundary(output, tail_start)) {
        ++tail_start;
    }

    // Never clip structured truncation reports out of the tail.
    for (std::string_view marker : {fs::READ_FILE_TRUNCATION_MARKER,
                                    search::GREP_TRUNCATION_MARKER,
                                    search::GLOB_TRUNCATION_MARKER}) {
        std::size_t pos = output.find(marker);
        if (pos != std::string::npos && pos > head_end && pos < tail_start) {
            tail_start = pos;
        }
    }

    std::string head = output.substr(0, head_end);
    std::string tail = (tail_start > head_end) ? output.substr(tail_start) : std::string{};
    const std::size_t omitted =
        (full_len > head.size() + tail.size()) ? (full_len - head.size() - tail.size()) : 0;

    return head + "\n\n[... TRUNCATED " + std::to_string(omitted) + " CHARACTERS (total: " +
           std::to_string(full_len) +
           " chars). Use specific commands, filters, or paginated tools to inspect specific "
           "sections ...]\n\n" +
           tail;
}

} // namespace marmel::harness
